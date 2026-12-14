#include "NXSSL.h"

#if defined(HX_NX)

// SSL.cpp has no internal caller of _hx_ssl_cert_load_defaults; only the
// generated Haxe code calls it through StdLibs.h. Renaming it while including
// the whole file keeps every other ssl symbol and lets us provide the Switch
// implementation of just that function.
#define _hx_ssl_cert_load_defaults _hx_ssl_cert_load_defaults_orig
#include "SSL.cpp"
#include "NXExtraCACerts.h"
#undef _hx_ssl_cert_load_defaults
#endif

Dynamic _hx_ssl_cert_load_defaults() {
#if defined(HX_NX)
	sslcert *chain = new sslcert();
	chain->create( NULL );

	// The console's own store always wins: it is the copy Nintendo keeps up to
	// date and the one HTTPS is supposed to use.
	if( hx_nx_ssl_load_root_certs( chain->c ) )
		return chain;

	// Fallback only for the boots/firmwares where the store cannot be read
	// (`sslGetCertificates` fails inside libnx). Without it those boots would
	// leave Haxe with no CA chain and every HTTPS handshake would fail.
	// Verification stays enabled: these are the same public roots browsers
	// trust.
	// mbedtls returns 0 when every certificate parsed, a positive number when
	// only some did, and a negative error when none parsed.
	int extra = mbedtls_x509_crt_parse( chain->c,
		(const unsigned char *)nx_extra_ca_pem, sizeof(nx_extra_ca_pem) );
	if( extra >= 0 ) {
		hx_nx_ssl_log("[HxNXRuntime/ssl] system root store unavailable; using the bundled Mozilla roots\n");
		return chain;
	}

	hx_nx_ssl_log("[HxNXRuntime/ssl] no CA roots available (bundled roots failed: -0x%04x); the next socket will retry\n",
		(unsigned)-extra);
	chain->destroy();
	return null();
#else
	return null();
#endif
}
