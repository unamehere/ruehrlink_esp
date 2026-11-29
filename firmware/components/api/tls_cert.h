#pragma once

#include <stddef.h>

#include "esp_err.h"

// Eigenes Schlüsselpaar + selbstsigniertes Zertifikat dieser Box für die verschlüsselte App-API (Port 8443).
// Die App vertraut keiner Zertifizierungsstelle, sondern genau diesem Zertifikat (Fingerabdruck, „Pinning“).

// Lädt Schlüssel und Zertifikat aus NVS (Namespace "tls") oder erzeugt sie beim ersten Start.
// Die PEM-Puffer bleiben bis zum Neustart gültig (der TLS-Server liest sie bei jeder Verbindung neu).
// Längen inklusive abschließender Null, wie esp_https_server sie für PEM erwartet.
esp_err_t tls_cert_load_or_create(const char *cn, const char **cert_pem, size_t *cert_len, const char **key_pem,
                                  size_t *key_len);

// SHA-256 über das Zertifikat (DER) als 64 Hex-Zeichen + Null; leer, solange nichts geladen ist.
const char *tls_cert_fingerprint(void);

// Löscht Schlüssel und Zertifikat (Werksreset mit "wipe"); beim nächsten Start entsteht ein neues Paar.
void tls_cert_erase(void);
