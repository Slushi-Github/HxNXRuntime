/*
 * NXPosixCompat.h - POSIX declarations that devkitA64's newlib hides.
 *
 * newlib only declares strdup()/strndup() in <string.h>, MSG_NOSIGNAL in
 * <sys/socket.h> and INADDR_NONE in <netinet/in.h> when __MISC_VISIBLE is set
 * or __POSIX_VISIBLE >= 200809. hxcpp's mysql group is compiled against the
 * mbedTLS configuration, which sets _POSIX_C_SOURCE to 200112L, and hxcpp's
 * precompiled header pulls the system headers in with that visibility first.
 * The result is that the declarations disappear and the mysql client fails:
 *
 *   my_api.cpp: error: 'strdup' was not declared in this scope
 *   socket.cpp: error: 'MSG_NOSIGNAL' was not declared in this scope
 *   socket.cpp: error: 'INADDR_NONE' was not declared in this scope
 *   socket.cpp: error: 'gethostbyname_r' was not declared in this scope
 *
 * hxcpp-nx worked around this by patching src/hx/libs/mysql directly.
 * libhxcpp is not modified here: this header is force-included into the
 * hxcpp_mysql group (xml/nx-files.xml) and supplies what newlib hid.
 * strdup()/strndup() already exist in libc, so the prototypes are enough.
 * gethostbyname_r() does not exist on Switch at all; the wrapper below is
 * built on libnx's gethostbyname() (libnx has no reentrant resolver, so the
 * shallow copy is not thread safe, which is fine for the mysql client here).
 */
#ifndef HX_NX_POSIX_COMPAT_H
#define HX_NX_POSIX_COMPAT_H

#if defined(__SWITCH__) || defined(HX_NX)

#include <stddef.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* The include guards above may already have been processed by hxcpp's
 * precompiled header with the lower visibility, in which case these macros
 * were never defined. Supply the values newlib would have given. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef INADDR_NONE
#define INADDR_NONE ((in_addr_t)0xffffffff)
#endif

#ifdef __cplusplus
extern "C" {
#endif

char *strdup(const char *s);
char *strndup(const char *s, size_t n);

/* netdb.h also hides gethostbyname() behind the same visibility macros. The
 * struct itself is always defined, so repeat only the prototype (a duplicate
 * declaration is harmless). */
struct hostent;
struct hostent *gethostbyname(const char *name);

#ifdef __cplusplus
}
#endif

static inline int nx_gethostbyname_r(const char *name, struct hostent *ret,
	char *buf, size_t buflen, struct hostent **result, int *h_errnop)
{
	struct hostent *found = gethostbyname(name);

	(void)buf;
	(void)buflen;

	if (found == NULL) {
		if (result != NULL)
			*result = NULL;
		if (h_errnop != NULL)
			*h_errnop = 1; /* HOST_NOT_FOUND */
		return -1;
	}

	if (ret != NULL) {
		/* Shallow copy: the strings still live in the resolver's static
		 * storage, but the caller only reads h_addr from it. */
		*ret = *found;
		if (result != NULL)
			*result = ret;
	} else if (result != NULL) {
		*result = found;
	}

	return 0;
}

#define gethostbyname_r(name, ret, buf, buflen, result, errnop) \
	nx_gethostbyname_r((name), (ret), (buf), (buflen), (result), (errnop))

#endif /* __SWITCH__ / HX_NX */

#endif /* HX_NX_POSIX_COMPAT_H */
