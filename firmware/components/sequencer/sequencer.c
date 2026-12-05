#include "sequencer.h"

#include <stdlib.h>
#include <string.h>

#include "appliance.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sequencer";

ESP_EVENT_DEFINE_BASE(SEQUENCER_EVENT);

#define TICK_MS          250
#define LEAD_S           2                          // nächsten Schritt so viele Sekunden vor Ablauf senden
#define ACK_WAIT_US      (7 * 1000000LL)            // der Treiber meldet nach 5 s selbst "nicht bestätigt"
#define MAX_RETRIES      2
#define RETRY_US         (1000 * 1000LL)           // Abstand zwischen Wiederholungen
#define RAMP_US          (800 * 1000LL)
#define PAUSE_MAX_US      (30LL * 60 * 1000000)
#define WAIT_START_MAX_US (30LL * 60 * 1000000)     // ohne Start am Gerät nicht dauerhaft warten
#define STOP_MAX_RETRIES  3                         // Stopp bei Fehler / laufender Maschine begrenzt wiederholen
#define STOP_ERR_US       (1000 * 1000LL)           // nach Sendefehler/Ablehnung bald erneut versuchen
#define STOP_WAIT_US      (3 * 1000000LL)           // time=1 s braucht ~1–2 s, bis die Maschine steht
#define FALLBACK_US       (10 * 1000000LL)          // falls die Restzeit der Maschine nicht kommt
#define HEATUP_MAX_US     (30LL * 60 * 1000000)     // Obergrenze fürs Aufheizen, solange der Maschinen-Timer steht (F43)
#define MAX_PLAN         16                         // Rampe + Zielwert
// 60-°C-Logik (B1): Ab hot_temp drosselt die KCL95 die Stufe selbst, wird der Inhalt wieder kühler, geht sie
// aber nicht von selbst hoch (Anleitung Z. 3839–3843). Die Brücke sendet die gewünschte Stufe dann neu.
#define HOT_HYST_C       2                          // vorläufig, an der Maschine prüfen: so weit unter hot_temp
#define HOT_MIN_LEFT_S   (LEAD_S + 3)               // kurz vor Schrittende nicht mehr neu senden
#define REPUBLISH_US     (5 * 1000000LL)            // Stand spätestens so oft neu verteilen (verpasste Nachrichten, F26)

typedef struct {
    char program_id[32];
    char name[40];
    sequencer_step_t steps[SEQUENCER_MAX_STEPS];
    int n;
    bool bowl_check;
} job_t;

typedef enum { MSG_START, MSG_ABORT, MSG_STATUS, MSG_ACK } msg_type_t;

typedef struct {
    msg_type_t type;
    union {
        job_t *job;
        appliance_status_t st;
        bool ok;
    };
} msg_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static sequencer_info_t s_info;     // geteilt, nur unter s_lock

// Alles Folgende gehört dem Task.
static job_t s_job;
static int s_idx;
static appliance_status_t s_st;
static appliance_program_t s_plan[MAX_PLAN];
static int s_plan_n, s_plan_pos, s_retries;
static bool s_await_ack, s_need_start, s_seen_counting, s_rem_counting, s_defer_send;
static bool s_hot_limited;          // Stufe des laufenden Schritts ist wegen heißem Inhalt gedrosselt (B1)
static bool s_pub_retry;            // letzter Stand ging nicht raus (Ereignisschleife voll)
static bool s_stop_pending, s_stop_sent_ok;  // offener Stopp nach Abbruch/Ende, bis die Maschine steht
static int s_stop_retries;
static uint32_t s_dropped;          // verworfene Meldungen (Warteschlange voll), fürs Protokoll
static uint32_t s_overdue_rem_s;    // Restzeit am Bezugszeitpunkt s_overdue_ref (für overdue, F43)
static int64_t s_ack_deadline, s_next_send_at, s_step_started, s_overdue_ref, s_elapsed_us, s_last_tick,
    s_paused_since, s_waiting_since, s_stop_next_at, s_last_pub;
static sequencer_state_t s_state = SEQUENCER_IDLE;
static sequencer_reason_t s_reason = SEQUENCER_REASON_NONE;

// ---------------------------------------------------------------------------
// Hilfen

const char *sequencer_state_name(sequencer_state_t s)
{
    static const char *n[] = {"idle", "waiting_start", "running", "paused", "done", "aborted"};
    return s <= SEQUENCER_ABORTED ? n[s] : "idle";
}

const char *sequencer_reason_name(sequencer_reason_t r)
{
    static const char *n[] = {NULL,           "press_start", "lid_open", "bowl_missing", "machine_paused",
                              "disconnected", "no_ack",      "user",     "timeout"};
    return r <= SEQUENCER_REASON_TIMEOUT ? n[r] : NULL;
}

static bool is_active(sequencer_state_t s)
{
    return s == SEQUENCER_WAITING_START || s == SEQUENCER_RUNNING || s == SEQUENCER_PAUSED;
}

static int speed_index(const appliance_caps_t *c, uint8_t v)
{
    for (int i = 0; i < c->n_speeds; i++) {
        if (c->speeds[i].v == v) return i;
    }
    return -1;
}

static bool continuous(const appliance_caps_t *c, uint8_t v)
{
    int i = speed_index(c, v);
    return i >= 0 && c->speeds[i].group == APPLIANCE_SPEED_CONTINUOUS;
}

// Dauerstufe über der Grenze für heißen Inhalt?
static bool too_fast_when_hot(const appliance_caps_t *c, uint8_t v)
{
    return continuous(c, v) && speed_index(c, v) > speed_index(c, c->hot_speed_max);
}

static bool is_timer_step(const sequencer_step_t *s) { return s->speed == 0; }
static bool is_rest_step(const sequencer_step_t *s) { return s->speed == 0 && s->temperature == 0; }

// Schüssel-Erkennung nötig? Mit bowl_check == false nur bei Heizschritten (Induktion braucht die Metallschüssel, F49).
static bool needs_bowl(const sequencer_step_t *s, bool bowl_check) { return bowl_check || s->temperature > 0; }

static bool step_safe(const appliance_status_t *st, const sequencer_step_t *s, bool bowl_check)
{
    return st->lid_closed && (!needs_bowl(s, bowl_check) || st->bowl_fitted);
}

static sequencer_reason_t safety_reason(const appliance_status_t *st, const sequencer_step_t *s, bool bowl_check)
{
    return (needs_bowl(s, bowl_check) && !st->bowl_fitted) ? SEQUENCER_REASON_BOWL_MISSING : SEQUENCER_REASON_LID_OPEN;
}

// Läuft das Programm der Maschine? machineActive zählt – motorOn wechselt bei Rührintervallen (F11).
static bool started(const appliance_status_t *st) { return st->active || st->running || st->heating; }

// Läuft an der Maschine noch etwas oder steht vom vorigen Schritt noch eine Anzeige?
static bool machine_busy_or_shown(const appliance_status_t *st)
{
    return started(st) || st->keep_warm || st->remaining_s > 0 || st->speed_set > 0 || st->temp_set > 0;
}

static void publish(int64_t now)
{
    sequencer_info_t info;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_info.state = s_state;
    s_info.reason = s_reason;
    if (s_job.n > 0 && s_idx < s_job.n) {
        const sequencer_step_t *step = &s_job.steps[s_idx];
        s_info.step = s_idx + 1;
        s_info.n_steps = s_job.n;
        strlcpy(s_info.label, step->label, sizeof(s_info.label));
        if (is_timer_step(step)) {
            int64_t left = (int64_t)step->time_s * 1000000 - s_elapsed_us;
            s_info.step_remaining_s = left > 0 ? (uint32_t)((left + 999999) / 1000000) : 0;
        } else {
            s_info.step_remaining_s = s_st.remaining_s;
        }
    }
    info = s_info;
    xSemaphoreGive(s_lock);
    s_last_pub = now;
    if (esp_event_post(SEQUENCER_EVENT, SEQUENCER_EVENT_CHANGED, &info, sizeof(info), 0) != ESP_OK) {
        // Ereignisschleife voll: beim nächsten Takt noch einmal, sonst bleibt die App beim alten Stand (F26)
        if (!s_pub_retry) ESP_LOGW(TAG, "Stand nicht verteilt (%s) – wird nachgeholt", sequencer_state_name(s_state));
        s_pub_retry = true;
    } else {
        s_pub_retry = false;
    }
}

static void reset_step_clock(int64_t now)
{
    s_step_started = now;
    s_overdue_ref = now;
    s_overdue_rem_s = s_idx >= 0 && s_idx < s_job.n ? s_job.steps[s_idx].time_s : 0;
    s_seen_counting = false;
    s_rem_counting = false;
}

// [why]: Anlass in Worten, nur fürs Protokoll (Problem melden zeigt das Box-Log, F26).
static void set_state(sequencer_state_t st, sequencer_reason_t r, int64_t now, const char *why)
{
    if (st != s_state || r != s_reason) {
        ESP_LOGI(TAG, "Zustand: %s -> %s%s%s (Schritt %d/%d) – %s | Maschine: aktiv %d, Motor %d, heizt %d, Rest %lu s, "
                 "Kopf %d, Schuessel %d | Heap %u frei, %u am Stueck",
                 sequencer_state_name(s_state), sequencer_state_name(st), r ? " – " : "",
                 r ? sequencer_reason_name(r) : "", s_idx + 1, s_job.n, why, s_st.active, s_st.running, s_st.heating,
                 (unsigned long)s_st.remaining_s, s_st.lid_closed, s_st.bowl_fitted,
                 (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    if (st == SEQUENCER_RUNNING && s_state != SEQUENCER_RUNNING) {
        // Uhr des Schritts neu starten: Warte- und Pausenzeit zählt nicht (nur für die Rückfall-Zeit)
        reset_step_clock(now);
    }
    if (st == SEQUENCER_WAITING_START && (s_state != SEQUENCER_WAITING_START || r != s_reason)) {
        s_waiting_since = now;
    }
    s_state = st;
    s_reason = r;
    publish(now);
}

// ---------------------------------------------------------------------------
// Senden mit Bestätigung, Wiederholung und Rampe

static void clear_plan(void)
{
    s_plan_n = s_plan_pos = s_retries = 0;
    s_await_ack = false;
}

static void send_stop(int64_t now)
{
    if (!s_st.connected) {
        s_stop_pending = false;
        return;
    }
    esp_err_t err = appliance_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Stopp senden fehlgeschlagen: %s", esp_err_to_name(err));
        s_stop_sent_ok = false;
        s_stop_pending = true;
        s_stop_next_at = now + STOP_ERR_US;
        return;
    }
    s_stop_sent_ok = true;
    s_stop_pending = started(&s_st);
    s_stop_next_at = now + STOP_WAIT_US;
}

static void request_stop(int64_t now)
{
    s_stop_retries = 0;
    send_stop(now);
}

static void check_pending_stop(int64_t now)
{
    if (!s_stop_pending) return;
    if (uxQueueMessagesWaiting(s_queue) == 0) {
        appliance_status_t cur;
        appliance_get_status(&cur);
        s_st = cur;
    }
    if (!s_st.connected) {
        ESP_LOGW(TAG, "Stopp-Pruefung beendet: Maschine getrennt");
        s_stop_pending = false;
        return;
    }
    if (s_stop_sent_ok && !started(&s_st)) {
        s_stop_pending = false;
        return;
    }
    if (now < s_stop_next_at) return;
    if (s_stop_retries < STOP_MAX_RETRIES) {
        s_stop_retries++;
        ESP_LOGW(TAG, "Stopp wiederholen (%d/%d, aktiv %d, Motor %d, heizt %d)", s_stop_retries, STOP_MAX_RETRIES,
                 s_st.active, s_st.running, s_st.heating);
        send_stop(now);
    } else {
        ESP_LOGE(TAG, "Maschine nach %d Stopp-Wiederholungen noch aktiv (aktiv %d, Motor %d, heizt %d)",
                 STOP_MAX_RETRIES, s_st.active, s_st.running, s_st.heating);
        s_stop_pending = false;
    }
}

static void abort_seq(sequencer_reason_t r, int64_t now)
{
    clear_plan();
    bool unsent = s_defer_send;
    s_defer_send = false;
    bool rest = s_job.n > 0 && s_idx < s_job.n && is_rest_step(&s_job.steps[s_idx]);
    if (r != SEQUENCER_REASON_DISCONNECTED && ((!rest && !unsent) || machine_busy_or_shown(&s_st))) request_stop(now);
    else s_stop_pending = false;
    set_state(SEQUENCER_ABORTED, r, now, "Abbruch");
}

// Schritt (bzw. Restzeit davon) als Plan anlegen: Zwischenstufen der Rampe, dann der Zielwert.
static void plan_step(const sequencer_step_t *step, uint32_t time_s, bool ramp, int64_t now)
{
    const appliance_caps_t *c = appliance_caps();
    appliance_program_t target = {.temperature = step->temperature, .time_s = time_s, .speed = step->speed};
    if (s_st.bowl_temp >= c->hot_temp && too_fast_when_hot(c, target.speed)) {
        ESP_LOGW(TAG, "Inhalt heiss (%d C): Stufe %u auf %u begrenzt", s_st.bowl_temp, target.speed, c->hot_speed_max);
        target.speed = c->hot_speed_max;
        s_hot_limited = true;
    }
    clear_plan();
    if (ramp && s_st.running && continuous(c, s_st.speed_set) && continuous(c, target.speed)) {
        for (int i = speed_index(c, s_st.speed_set) + 1; i < speed_index(c, target.speed) && s_plan_n < MAX_PLAN - 1; i++) {
            s_plan[s_plan_n] = target;
            s_plan[s_plan_n++].speed = c->speeds[i].v;
        }
    }
    s_plan[s_plan_n++] = target;
    s_next_send_at = now;
}

static void send_planned(int64_t now)
{
    s_defer_send = false;
    const appliance_program_t *p = &s_plan[s_plan_pos];
    esp_err_t err = appliance_send(p);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Senden fehlgeschlagen: %s", esp_err_to_name(err));
        abort_seq(err == ESP_ERR_INVALID_STATE ? SEQUENCER_REASON_DISCONNECTED : SEQUENCER_REASON_NO_ACK, now);
        return;
    }
    ESP_LOGI(TAG, "-> Schritt %d: %d C, %lu s, Stufe %u%s", s_idx + 1, p->temperature, (unsigned long)p->time_s,
             p->speed, s_plan_pos + 1 < s_plan_n ? " (Rampe)" : "");
    s_await_ack = true;
    s_ack_deadline = now + ACK_WAIT_US;
}

// Schritt ist bei der Maschine angekommen.
static void step_sent(int64_t now)
{
    reset_step_clock(now);
    if (s_need_start) {
        s_need_start = false;
        if (started(&s_st)) set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "bestaetigt, Maschine laeuft schon");
        else set_state(SEQUENCER_WAITING_START, SEQUENCER_REASON_PRESS_START, now, "bestaetigt, warte auf Knopf");
    } else {
        publish(now);
    }
}

static void on_ack(bool ok, int64_t now)
{
    if (!s_await_ack) {
        if (s_stop_pending && !ok) {
            ESP_LOGW(TAG, "Stopp nicht bestaetigt – erneuter Versuch");
            s_stop_sent_ok = false;
            if (s_stop_next_at > now + STOP_ERR_US) s_stop_next_at = now + STOP_ERR_US;
        }
        return;
    }
    s_await_ack = false;
    if (!ok) {
        if (s_retries < MAX_RETRIES) {
            s_retries++;
            ESP_LOGW(TAG, "keine Bestaetigung – Wiederholung %d in 1 s", s_retries);
            s_next_send_at = now + RETRY_US;
        } else {
            abort_seq(SEQUENCER_REASON_NO_ACK, now);
        }
        return;
    }
    s_retries = 0;
    ESP_LOGI(TAG, "<- bestaetigt");
    if (++s_plan_pos < s_plan_n) {
        s_next_send_at = now + RAMP_US;
    } else {
        clear_plan();
        step_sent(now);
    }
}

// ---------------------------------------------------------------------------
// Ablauf

static void pause_seq(sequencer_reason_t r, int64_t now)
{
    clear_plan();
    s_paused_since = now;
    set_state(SEQUENCER_PAUSED, r, now, "Status");
}

static void begin_step(int idx, int64_t now)
{
    const sequencer_step_t *prev = idx > 0 ? &s_job.steps[idx - 1] : NULL;
    s_idx = idx;
    s_elapsed_us = 0;
    s_hot_limited = false;
    s_defer_send = false;
    const sequencer_step_t *step = &s_job.steps[idx];
    if (is_rest_step(step)) {
        // Ruheschritte laufen nur in der Box (F44): kein setProgramme, sofort aktiv, kein Warten auf ACK/Knopf.
        clear_plan();
        s_need_start = false;
        reset_step_clock(now);
        // Noch an der KCL95 prüfen: leert appliance_stop() (time=1 s) eine laufende/stehende Anzeige sauber,
        // ohne einen nicht startbaren 1-s-Timer stehen zu lassen?
        if (s_st.connected && machine_busy_or_shown(&s_st)) request_stop(now);
        ESP_LOGI(TAG, "Schritt %d/%d: Ruheschritt (%lu s, nur in der Box)", idx + 1, s_job.n,
                 (unsigned long)step->time_s);
        set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "Ruheschritt (nur in der Box)");
        return;
    }
    // Nach einem Ruheschritt oder Schritt ohne Motor startet die KCL95 nicht von selbst (F10, F44):
    // gleich nach dem Senden „Knopf drücken“ melden statt abzuwarten.
    if (prev && ((is_rest_step(prev) && !is_rest_step(step)) || (is_timer_step(prev) && !is_timer_step(step)))) {
        s_need_start = true;
    }
    // War Kopf/Schüssel während des vorigen Ruheschritts noch offen (oder fehlt bei einem Heizschritt die
    // erkannte Schüssel trotz bowlCheck == false), erst senden, wenn alles bereit ist.
    if (!step_safe(&s_st, step, s_job.bowl_check)) {
        s_defer_send = true;
        s_need_start = true;
        pause_seq(safety_reason(&s_st, step, s_job.bowl_check), now);
        return;
    }
    plan_step(step, step->time_s, true, now);
    if (s_need_start) set_state(SEQUENCER_WAITING_START, SEQUENCER_REASON_NONE, now, "Schritt senden");
    else publish(now);
}

static void finish(int64_t now)
{
    const sequencer_step_t *step = &s_job.steps[s_idx];
    s_defer_send = false;
    // Heizen ohne Motor und noch laufende Motor-Schritte (z. B. overdue) am Ende stoppen; bei Ruheschritten läuft
    // an der Maschine nichts (F44). Warmhalten (F4) startet die KCL95 selbst – das beendet der Nutzer in der App.
    if ((is_timer_step(step) && !is_rest_step(step)) || (started(&s_st) && !s_st.keep_warm)) request_stop(now);
    set_state(SEQUENCER_DONE, SEQUENCER_REASON_NONE, now, "letzter Schritt abgelaufen");
}

static void step_end(int64_t now)
{
    if (s_idx + 1 < s_job.n) begin_step(s_idx + 1, now);
    else finish(now);
}

// Nach Schüssel/Kopf: Die KCL95 hat ihr Programm selbst angehalten und behält Restzeit und Stufe; in diesem
// Zustand lehnt sie neue Werte ab (gemessen 13.11., F12). Also nichts senden – nur auf den Knopfdruck warten.
// Läuft sie in derselben Meldung schon wieder (Knopf sofort gedrückt), gleich weiter – sonst bliebe der Ablauf bei
// „Knopf drücken“ stehen (F26).
// Ausnahme Ruheschritt (speed == 0 && temperature == 0): an der Maschine läuft nichts zum Starten – direkt weiter.
static void resume_after_safety(int64_t now)
{
    if (s_idx < s_job.n && is_rest_step(&s_job.steps[s_idx])) {
        s_defer_send = false;
        s_need_start = false;
        set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "Kopf/Schuessel wieder ok, Ruheschritt laeuft weiter");
        return;
    }
    if (s_defer_send && s_idx < s_job.n) {
        const sequencer_step_t *step = &s_job.steps[s_idx];
        s_need_start = true;
        plan_step(step, step->time_s, true, now);
        set_state(SEQUENCER_WAITING_START, SEQUENCER_REASON_NONE, now, "Kopf/Schuessel wieder ok, Schritt senden");
        return;
    }
    if (s_need_start) {
        // Schritt war beim Öffnen noch nicht bestätigt: der Plan ist verworfen, step_sent() kommt nicht mehr
        ESP_LOGW(TAG, "Schritt %d war beim Oeffnen noch nicht bestaetigt", s_idx + 1);
        s_need_start = false;
    }
    if (s_idx < s_job.n && is_rest_step(&s_job.steps[s_idx])) {
        set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "Kopf/Schuessel wieder ok, Ruheschritt laeuft weiter");
    } else if (started(&s_st)) {
        set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "Kopf/Schuessel wieder ok, laeuft schon");
    } else {
        set_state(SEQUENCER_WAITING_START, SEQUENCER_REASON_PRESS_START, now, "Kopf/Schuessel wieder ok");
    }
}

static void start_job(job_t *job, int64_t now)
{
    s_job = *job;
    free(job);
    clear_plan();
    s_stop_pending = false;
    s_stop_retries = 0;
    s_waiting_since = now;
    s_defer_send = false;
    appliance_get_status(&s_st);  // frischer Stand, falls im Leerlauf Meldungen verloren gingen (F26)
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_info, 0, sizeof(s_info));
    strlcpy(s_info.program_id, s_job.program_id, sizeof(s_info.program_id));
    strlcpy(s_info.name, s_job.name, sizeof(s_info.name));
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Programm \"%s\" (%s) mit %d Schritten%s", s_job.name, s_job.program_id[0] ? s_job.program_id : "inline",
             s_job.n, s_job.bowl_check ? "" : " (ohne Schuessel-Pruefung bei 0 C)");
    s_need_start = true;
    s_state = SEQUENCER_WAITING_START;
    s_reason = SEQUENCER_REASON_NONE;
    begin_step(0, now);
}

static void on_status(const appliance_status_t *st, int64_t now)
{
    appliance_status_t prev = s_st;
    s_st = *st;
    if (s_stop_pending && (!st->connected || (s_stop_sent_ok && !started(st)))) {
        s_stop_pending = false;
    }
    if (!is_active(s_state)) return;

    if (!st->connected) {
        abort_seq(SEQUENCER_REASON_DISCONNECTED, now);
        return;
    }
    const sequencer_step_t *step = s_idx < s_job.n ? &s_job.steps[s_idx] : NULL;
    if (!step) return;
    bool rest = is_rest_step(step);
    bool safe = step_safe(st, step, s_job.bowl_check);
    // Ruheschritt (F44): an der Maschine läuft nichts – Kopf/Schüssel öffnen pausiert nicht.
    if (!rest && !safe && s_state != SEQUENCER_PAUSED) {
        pause_seq(safety_reason(st, step, s_job.bowl_check), now);
        return;
    }
    if (s_state == SEQUENCER_PAUSED) {
        if (safe && (s_reason == SEQUENCER_REASON_LID_OPEN || s_reason == SEQUENCER_REASON_BOWL_MISSING)) {
            resume_after_safety(now);
        } else if (s_reason == SEQUENCER_REASON_MACHINE_PAUSED && started(st)) {
            set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "am Geraet fortgesetzt");
        } else if (!rest && !safe && s_reason != SEQUENCER_REASON_LID_OPEN &&
                   s_reason != SEQUENCER_REASON_BOWL_MISSING) {
            pause_seq(safety_reason(st, step, s_job.bowl_check), now);
        }
        return;
    }
    if (s_state == SEQUENCER_WAITING_START) {
        if (started(st) != started(&prev) || st->lid_closed != prev.lid_closed) {
            ESP_LOGI(TAG, "warte auf Start: aktiv %d, Motor %d, heizt %d, Rest %lu s, Plan %d/%d%s", st->active, st->running,
                     st->heating, (unsigned long)st->remaining_s, s_plan_pos, s_plan_n,
                     s_await_ack ? ", warte auf Bestaetigung" : "");
        }
        if (started(st) && s_plan_n == 0) set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "Knopf gedrueckt");
        return;
    }
    // RUNNING: am Gerät angehalten? (nicht kurz vor Schrittende und nicht nach einer Ruhephase)
    if (!is_timer_step(step) && s_plan_n == 0 && started(&prev) && !started(st) && st->remaining_s > LEAD_S) {
        pause_seq(SEQUENCER_REASON_MACHINE_PAUSED, now);
        return;
    }
    // Inhalt heiß geworden: die Maschine drosselt eine schnellere Dauerstufe selbst (B1)
    const appliance_caps_t *c = appliance_caps();
    if (c && !is_timer_step(step) && st->bowl_temp >= c->hot_temp && too_fast_when_hot(c, step->speed)) {
        if (!s_hot_limited) ESP_LOGI(TAG, "Inhalt heiss (%d C): Maschine drosselt Stufe %u", st->bowl_temp, step->speed);
        s_hot_limited = true;
    }
    // Restzeit läuft: Stand sekündlich an die App (Ring füllt sich, F9)
    if (!is_timer_step(step) && st->remaining_s != prev.remaining_s) {
        if (s_plan_n == 0) {
            // F43: Bezugszeitpunkt für overdue mit der echten Maschinen-Restzeit nachführen.
            // Steigt remaining_s (neuer Schritt übernommen), gilt das Zählen erst beim ersten Herunterzählen.
            s_rem_counting = st->remaining_s < prev.remaining_s;
            s_overdue_ref = now;
            s_overdue_rem_s = st->remaining_s;
        }
        publish(now);
    }
}

static void tick(int64_t now)
{
    int64_t dt = s_last_tick ? now - s_last_tick : 0;
    s_last_tick = now;
    if (!is_active(s_state)) {
        check_pending_stop(now);
        return;
    }

    // Rückfall: eine verworfene Statusmeldung (Warteschlange voll) nachholen. Nur bei leerer Warteschlange,
    // sonst käme danach noch eine ältere Meldung und der Stand spränge zurück.
    if (uxQueueMessagesWaiting(s_queue) == 0) {
        appliance_status_t cur;
        appliance_get_status(&cur);
        if (memcmp(&cur, &s_st, sizeof(cur)) != 0) {
            on_status(&cur, now);
            if (!is_active(s_state)) return;
        }
    }
    if (s_pub_retry || now - s_last_pub >= REPUBLISH_US) publish(now);

    // Plan abarbeiten (Rampe, Wiederholungen)
    if (s_plan_n > 0) {
        if (!s_await_ack && now >= s_next_send_at) send_planned(now);
        else if (s_await_ack && now > s_ack_deadline) on_ack(false, now);
        return;
    }
    if (s_state == SEQUENCER_PAUSED) {
        if (now - s_paused_since > PAUSE_MAX_US) abort_seq(SEQUENCER_REASON_TIMEOUT, now);
        return;
    }
    if (s_state == SEQUENCER_WAITING_START) {
        // Absicherung: läuft die Maschine schon, ohne dass on_status() es gesehen hat (F26) → weiter
        if (started(&s_st)) set_state(SEQUENCER_RUNNING, SEQUENCER_REASON_NONE, now, "Maschine laeuft (Takt)");
        else if (now - s_waiting_since > WAIT_START_MAX_US) abort_seq(SEQUENCER_REASON_TIMEOUT, now);
        return;
    }
    if (s_state != SEQUENCER_RUNNING) return;

    const sequencer_step_t *step = &s_job.steps[s_idx];
    bool last = s_idx + 1 >= s_job.n;
    if (is_timer_step(step)) {
        s_elapsed_us += dt;
        if (s_elapsed_us >= (int64_t)step->time_s * 1000000) step_end(now);
        else if (now - s_last_pub >= 1000000) publish(now);
        return;
    }
    if (s_st.remaining_s > LEAD_S) s_seen_counting = true;
    // Wieder unter der Grenze: gewünschte Stufe für die Restzeit neu senden (B1). Die KCL95 erhöht sie nicht selbst.
    const appliance_caps_t *c = appliance_caps();
    if (s_hot_limited && c && started(&s_st) && s_st.bowl_temp <= c->hot_temp - HOT_HYST_C &&
        s_st.remaining_s > HOT_MIN_LEFT_S) {
        s_hot_limited = false;
        ESP_LOGI(TAG, "Inhalt wieder %d C: Stufe %u neu senden (Rest %lu s)", s_st.bowl_temp, step->speed,
                 (unsigned long)s_st.remaining_s);
        plan_step(step, s_st.remaining_s, true, now);
        return;
    }
    // F43: Die KCL95 hält ihren Timer beim Aufheizen an, bis die Zieltemperatur erreicht ist.
    // Solange ein Heizschritt aktiv ist, die Maschine eine Restzeit meldet (remaining_s > 0) und noch nicht
    // herunterzählt, verlängern wir den Bezugszeitpunkt (gedeckelt auf HEATUP_MAX_US). Kommt gar keine Restzeit
    // (remaining_s == 0), greift wie bisher der Rückfall nach step->time_s + FALLBACK_US.
    if (step->temperature > 0 && started(&s_st) && s_st.remaining_s > 0 && !s_rem_counting &&
        now - s_step_started < HEATUP_MAX_US) {
        s_overdue_ref = now;
    }
    bool overdue = now - s_overdue_ref > (int64_t)s_overdue_rem_s * 1000000 + FALLBACK_US;
    if (overdue) {
        ESP_LOGW(TAG, "Schritt %d ueberfaellig (Rest %lu s, zaehlt %d) – Rueckfall", s_idx + 1,
                 (unsigned long)s_st.remaining_s, s_rem_counting);
    }
    if (last) {
        if ((s_seen_counting && !started(&s_st) && s_st.remaining_s == 0) || overdue) finish(now);
    } else if ((s_seen_counting && s_st.remaining_s <= LEAD_S) || overdue) {
        step_end(now);
    }
}

static void task(void *arg)
{
    msg_t m;
    for (;;) {
        bool got = xQueueReceive(s_queue, &m, pdMS_TO_TICKS(TICK_MS)) == pdTRUE;
        int64_t now = esp_timer_get_time();
        if (got) {
            switch (m.type) {
            case MSG_START: start_job(m.job, now); break;
            case MSG_ABORT:
                if (is_active(s_state)) abort_seq(SEQUENCER_REASON_USER, now);
                break;
            case MSG_STATUS: on_status(&m.st, now); break;
            case MSG_ACK: on_ack(m.ok, now); break;
            }
        }
        tick(now);
    }
}

static void on_appliance_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    msg_t m;
    if (id == APPLIANCE_EVENT_STATUS) {
        m.type = MSG_STATUS;
        m.st = *(appliance_status_t *)data;
    } else if (id == APPLIANCE_EVENT_ACK) {
        m.type = MSG_ACK;
        m.ok = *(bool *)data;
    } else {
        return;
    }
    if (xQueueSend(s_queue, &m, 0) != pdTRUE) {
        // Status holt tick() nach; eine verlorene Bestätigung fängt die Wartezeit ab
        if ((s_dropped++ % 20) == 0) {
            ESP_LOGW(TAG, "Warteschlange voll – %s verworfen (%lu insgesamt)", m.type == MSG_ACK ? "Bestaetigung" : "Status",
                     (unsigned long)s_dropped);
        }
    }
}

// ---------------------------------------------------------------------------
// Öffentlich

static esp_err_t validate(const sequencer_step_t *steps, int n, sequencer_error_t *err)
{
    const appliance_caps_t *c = appliance_caps();
    err->step = -1;
    if (!c) return (err->code = "not_connected"), ESP_ERR_INVALID_STATE;
    if (n <= 0) return (err->code = "empty"), ESP_ERR_INVALID_ARG;
    if (n > SEQUENCER_MAX_STEPS) return (err->code = "too_many"), ESP_ERR_INVALID_ARG;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        const sequencer_step_t *s = &steps[i];
        err->step = i;
        bool temp_ok = s->temperature == 0 || (s->temperature >= c->temp_min && s->temperature <= c->temp_max);
        if (!temp_ok || speed_index(c, s->speed) < 0 || s->time_s == 0 || s->time_s > c->time_max_s) {
            return (err->code = "range"), ESP_ERR_INVALID_ARG;
        }
        if (s->temperature >= c->hot_temp && too_fast_when_hot(c, s->speed)) {
            return (err->code = "hot_speed"), ESP_ERR_INVALID_ARG;
        }
        total += s->time_s;
    }
    err->step = -1;
    if (total > c->time_max_s) return (err->code = "total_time"), ESP_ERR_INVALID_ARG;
    if (steps[0].speed == 0 && steps[0].temperature == 0) {
        err->step = 0;
        return (err->code = "first_step"), ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t sequencer_start(const char *program_id, const char *name, const sequencer_step_t *steps, int n,
                          bool bowl_check, sequencer_error_t *err)
{
    esp_err_t e = validate(steps, n, err);
    if (e != ESP_OK) return e;
    appliance_status_t st;
    appliance_get_status(&st);
    if (!st.connected) return (err->code = "not_connected"), ESP_ERR_INVALID_STATE;
    if (!step_safe(&st, &steps[0], bowl_check)) return (err->code = "not_ready"), ESP_ERR_INVALID_STATE;

    job_t *job = calloc(1, sizeof(job_t));
    if (!job) return ESP_ERR_NO_MEM;
    strlcpy(job->program_id, program_id ? program_id : "", sizeof(job->program_id));
    strlcpy(job->name, name ? name : "", sizeof(job->name));
    memcpy(job->steps, steps, n * sizeof(sequencer_step_t));
    job->n = n;
    job->bowl_check = bowl_check;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = is_active(s_info.state);
    if (!busy) s_info.state = SEQUENCER_WAITING_START;  // reserviert, der Task füllt den Rest
    xSemaphoreGive(s_lock);
    if (busy) {
        free(job);
        return (err->code = "busy"), ESP_ERR_INVALID_STATE;
    }
    msg_t m = {.type = MSG_START, .job = job};
    if (xQueueSend(s_queue, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(job);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_info.state = SEQUENCER_IDLE;
        xSemaphoreGive(s_lock);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t sequencer_abort(void)
{
    if (!sequencer_active()) return ESP_ERR_INVALID_STATE;
    msg_t m = {.type = MSG_ABORT};
    return xQueueSend(s_queue, &m, pdMS_TO_TICKS(100)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool sequencer_active(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool a = is_active(s_info.state);
    xSemaphoreGive(s_lock);
    return a;
}

void sequencer_get(sequencer_info_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_info;
    xSemaphoreGive(s_lock);
}

esp_err_t sequencer_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(16, sizeof(msg_t));
    if (!s_lock || !s_queue) return ESP_ERR_NO_MEM;
    appliance_get_status(&s_st);
    if (xTaskCreate(task, "sequencer", 4096, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return esp_event_handler_register(APPLIANCE_EVENT, ESP_EVENT_ANY_ID, on_appliance_event, NULL);
}
