#pragma once
#include "mbedtls/x509_crt.h"

// Loads the trusted root certificates from the HorizonOS store into `chain`.
// Returns true only when at least one trusted certificate was parsed: a failed
// or empty store must not look like a successful load, because Haxe caches the
// resulting chain for the rest of the process.
bool hx_nx_ssl_load_root_certs(mbedtls_x509_crt *chain);

// Writes one line to stdout (nxlink) and flushes it, so the certificate path
// can be diagnosed on hardware without attaching a debugger.
void hx_nx_ssl_log(const char *fmt, ...);
