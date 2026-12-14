#include "NXSSL.h"

#if defined(HX_NX)
#include <switch.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

void hx_nx_ssl_log(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vprintf(fmt, args);
	va_end(args);
	fflush(stdout);
}

typedef struct
{
	u32 entries;
	u32 untrusted;
	u32 parsed;
	u32 failed;
	u32 out_of_bounds;
} HxNxSslStoreStats;

// libnx converts each cert_data offset into a pointer by adding the buffer
// address, but stops at the first entry it considers invalid. Entries before
// that point hold pointers; the rest still hold offsets.
static uintptr_t hx_nx_ssl_entry_offset(const SslBuiltInCertificateInfo *info,
	uintptr_t base, u32 buf_size)
{
	const uintptr_t value = (uintptr_t)info->cert_data;

	if (value >= base && value < base + (uintptr_t)buf_size)
		return value - base;
	return value;
}

static void hx_nx_ssl_parse_entries(void *buf, u32 buf_size, u32 entry_count,
	mbedtls_x509_crt *chain, HxNxSslStoreStats *stats)
{
	const SslBuiltInCertificateInfo *infos = (const SslBuiltInCertificateInfo *)buf;
	const uintptr_t base = (uintptr_t)buf;

	for (u32 i = 0; i < entry_count; i++)
	{
		const SslBuiltInCertificateInfo *info = &infos[i];
		stats->entries++;

		if (info->status != SslTrustedCertStatus_EnabledTrusted)
		{
			stats->untrusted++;
			continue;
		}

		const uintptr_t offset = hx_nx_ssl_entry_offset(info, base, buf_size);
		const uintptr_t end = offset + (uintptr_t)info->cert_size;
		if (info->cert_size == 0 || offset >= (uintptr_t)buf_size || end > (uintptr_t)buf_size || end < offset)
		{
			stats->out_of_bounds++;
			if (stats->out_of_bounds <= 3)
				hx_nx_ssl_log("[HxNXRuntime/ssl] certificate %u entry out of bounds (status %u, size %llu, offset 0x%llx, buffer %u)\n",
					(unsigned)info->cert_id, (unsigned)info->status,
					(unsigned long long)info->cert_size,
					(unsigned long long)offset, (unsigned)buf_size);
			continue;
		}

		int ret = mbedtls_x509_crt_parse_der(chain,
			(unsigned char *)(base + offset), (size_t)info->cert_size);
		if (ret == 0)
		{
			stats->parsed++;
		}
		else
		{
			stats->failed++;
			if (stats->failed <= 3)
				hx_nx_ssl_log("[HxNXRuntime/ssl] certificate %u did not parse: -0x%04x\n",
					(unsigned)info->cert_id, (unsigned)-ret);
		}
	}
}

// libnx discards the real entry count when its post-check rejects the buffer.
// The service ends the metadata array with a terminator entry (id All, status
// Invalid, size 0), so recover the count from that marker.
static u32 hx_nx_ssl_scan_entry_count(void *buf, u32 buf_size)
{
	const SslBuiltInCertificateInfo *infos = (const SslBuiltInCertificateInfo *)buf;
	const u32 limit = buf_size / (u32)sizeof(SslBuiltInCertificateInfo);

	for (u32 i = 0; i < limit && i < 1024; i++)
	{
		if (infos[i].cert_id == (u32)SslCaCertificateId_All
			&& infos[i].status == (u32)SslTrustedCertStatus_Invalid
			&& infos[i].cert_size == 0)
			return i;
	}

	if (limit == 0)
		return 0;

	// No terminator found: the first certificate offset still marks where the
	// metadata array ends.
	const uintptr_t first = hx_nx_ssl_entry_offset(&infos[0], (uintptr_t)buf, buf_size);
	const uintptr_t metadata_end = sizeof(SslBuiltInCertificateInfo);
	if (first >= metadata_end && first <= (uintptr_t)buf_size && (first % metadata_end) == 0)
		return (u32)(first / metadata_end);

	return 0;
}

// Custom way of loading root certificates on Switch 
// (Thanks CRobes on Discord for telling me that I had to modify this function)
bool hx_nx_ssl_load_root_certs(mbedtls_x509_crt *chain)
{
	if (!chain)
		return false;

	Result rc = sslInitialize(3);
	if (R_FAILED(rc))
	{
		hx_nx_ssl_log("[HxNXRuntime/ssl] sslInitialize failed: 0x%08x\n", (unsigned)rc);
		return false;
	}

	const u32 fw = hosversionGet();
	u32 id = SslCaCertificateId_All;
	u32 buf_size = 0;
	u32 count = 0;

	rc = sslGetCertificateBufSize(&id, 1, &buf_size);
	if (R_FAILED(rc) || !buf_size)
	{
		hx_nx_ssl_log("[HxNXRuntime/ssl] certificate size query failed on firmware %u.%u.%u: 0x%08x (size %u)\n",
			(unsigned)HOSVER_MAJOR(fw), (unsigned)HOSVER_MINOR(fw), (unsigned)HOSVER_MICRO(fw),
			(unsigned)rc, (unsigned)buf_size);
		sslExit();
		return false;
	}

	// The service reads this buffer through a MapAlias descriptor, which is
	// mapped page by page: the address has to be page aligned. malloc only
	// promises 8/16 bytes, so an unaligned buffer depends on where the heap
	// happens to be, which makes the call fail or succeed with no relation to
	// the certificates themselves.
	void *buf = NULL;
	u32 call_size = 0;
	{
		const size_t alloc_size = (buf_size + 0xFFF) & ~(size_t)0xFFF;
		buf = memalign(0x1000, alloc_size);
		if (!buf)
		{
			hx_nx_ssl_log("[HxNXRuntime/ssl] could not allocate %u bytes for the certificate store\n",
				(unsigned)buf_size);
			sslExit();
			return false;
		}
		call_size = buf_size;
	}

	rc = sslGetCertificates(buf, call_size, &id, 1, &count);

	// libnx raises LibnxError_ShouldNotHappen from its client-side post-check
	// when it thinks an entry points outside the buffer, after the service
	// already returned the output. Retry once with a much larger buffer, then,
	// if it still rejects it, parse the service output ourselves with bounds
	// checks per entry. The buffer is reallocated because the failed call may
	// already have rewritten part of the entry array.
	if (rc == MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen))
	{
		hx_nx_ssl_log("[HxNXRuntime/ssl] sslGetCertificates rejected the buffer on firmware %u.%u.%u (0x%08x, size %u); retrying with headroom\n",
			(unsigned)HOSVER_MAJOR(fw), (unsigned)HOSVER_MINOR(fw), (unsigned)HOSVER_MICRO(fw),
			(unsigned)rc, (unsigned)call_size);
		free(buf);
		const size_t retry_size = ((size_t)buf_size + 0x40000 + 0xFFF) & ~(size_t)0xFFF;
		buf = memalign(0x1000, retry_size);
		if (buf)
		{
			call_size = (u32)retry_size;
			rc = sslGetCertificates(buf, call_size, &id, 1, &count);
		}
	}

	HxNxSslStoreStats stats = {0};
	bool raw_store = false;

	if (!buf)
	{
		hx_nx_ssl_log("[HxNXRuntime/ssl] could not allocate the retry buffer\n");
	}
	else if (R_FAILED(rc) && rc != MAKERESULT(Module_Libnx, LibnxError_ShouldNotHappen))
	{
		const SslBuiltInCertificateInfo *raw = (const SslBuiltInCertificateInfo *)buf;
		hx_nx_ssl_log("[HxNXRuntime/ssl] sslGetCertificates failed on firmware %u.%u.%u: 0x%08x (size %u, first entry: id=%u status=%u cert_size=%llu cert_data=0x%llx)\n",
			(unsigned)HOSVER_MAJOR(fw), (unsigned)HOSVER_MINOR(fw), (unsigned)HOSVER_MICRO(fw),
			(unsigned)rc, (unsigned)call_size,
			(unsigned)raw[0].cert_id, (unsigned)raw[0].status,
			(unsigned long long)raw[0].cert_size,
			(unsigned long long)(uintptr_t)raw[0].cert_data);
	}
	else
	{
		u32 entry_count = count;

		if (R_FAILED(rc))
		{
			raw_store = true;
			entry_count = hx_nx_ssl_scan_entry_count(buf, call_size);
			const SslBuiltInCertificateInfo *raw = (const SslBuiltInCertificateInfo *)buf;
			hx_nx_ssl_log("[HxNXRuntime/ssl] sslGetCertificates still rejected the buffer on firmware %u.%u.%u (0x%08x, size %u, buffer 0x%llx, first entry: id=%u status=%u cert_size=%llu cert_data=0x%llx)\n",
				(unsigned)HOSVER_MAJOR(fw), (unsigned)HOSVER_MINOR(fw), (unsigned)HOSVER_MICRO(fw),
				(unsigned)rc, (unsigned)call_size, (unsigned long long)(uintptr_t)buf,
				(unsigned)raw[0].cert_id, (unsigned)raw[0].status,
				(unsigned long long)raw[0].cert_size,
				(unsigned long long)(uintptr_t)raw[0].cert_data);
			hx_nx_ssl_log("[HxNXRuntime/ssl] parsing %u entries from the service output with bounds checks\n",
				(unsigned)entry_count);
		}

		const u32 max_entries = call_size / (u32)sizeof(SslBuiltInCertificateInfo);
		if (entry_count > max_entries)
			entry_count = max_entries;

		hx_nx_ssl_parse_entries(buf, call_size, entry_count, chain, &stats);
	}

	if (buf)
		free(buf);
	sslExit();

	// Only a store with problems needs a summary; a successful read stays
	// quiet.
	if ((R_SUCCEEDED(rc) || raw_store) && stats.parsed == 0)
	{
		hx_nx_ssl_log("[HxNXRuntime/ssl] system store: %u entries, %u trusted, %u parsed, %u skipped, %u failed, %u out of bounds\n",
			(unsigned)stats.entries, (unsigned)(stats.entries - stats.untrusted),
			(unsigned)stats.parsed, (unsigned)stats.untrusted,
			(unsigned)stats.failed, (unsigned)stats.out_of_bounds);
		u64 ts = 0;
		if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &ts)))
			hx_nx_ssl_log("[HxNXRuntime/ssl] system clock: %llu\n", (unsigned long long)ts);
	}
	else if (raw_store)
	{
		hx_nx_ssl_log("[HxNXRuntime/ssl] parsed %u system roots from the rejected buffer (%u skipped, %u out of bounds)\n",
			(unsigned)stats.parsed, (unsigned)stats.untrusted, (unsigned)stats.out_of_bounds);
	}

	return stats.parsed > 0;
}

#if defined(MBEDTLS_ENTROPY_HARDWARE_ALT)
// HorizonOS has no /dev/urandom, so mbedtls must get entropy from the platform.
// DevkitA64/libnx exposes the kernel RNG through randomGet().
extern "C" int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen)
{
	(void)data;
	randomGet(output, len);
	*olen = len;
	return 0;
}
#endif

#if defined(MBEDTLS_PLATFORM_TIME_ALT)
#include <mbedtls/platform_time.h>

// devkitA64's newlib `time()` is not wired to the HorizonOS RTC in devkitA64, so mbedtls
// would see certificates as "not yet valid". Use the time service instead.
static mbedtls_time_t hx_nx_mbedtls_time(mbedtls_time_t *timer)
{
	u64 ts = 0;
	if (R_FAILED(timeGetCurrentTime(TimeType_UserSystemClock, &ts)))
		ts = (u64)time(NULL);
	if (timer)
		*timer = (mbedtls_time_t)ts;
	return (mbedtls_time_t)ts;
}

static struct NxMbedtlsTimeInit
{
	NxMbedtlsTimeInit()
	{
		mbedtls_platform_set_time(hx_nx_mbedtls_time);
	}
} s_nx_mbedtls_time_init;
#endif

#if defined(MBEDTLS_PLATFORM_MS_TIME_ALT)
#include <mbedtls/platform_time.h>
// mbedtls' built-in millisecond clock needs POSIX clock_gettime, which
// devkitA64's newlib does not expose. The ARM system tick is monotonic.
extern "C" mbedtls_ms_time_t mbedtls_ms_time(void)
{
	u64 freq = armGetSystemTickFreq();
	return (mbedtls_ms_time_t)(armGetSystemTick() / (freq / 1000));
}
#endif
#endif
