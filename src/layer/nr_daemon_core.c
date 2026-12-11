#define _CRT_SECURE_NO_WARNINGS
/* POSIX.1-2008 with XSI: glibc 2.44 declares realpath only for XSI or _DEFAULT_SOURCE. */
#define _XOPEN_SOURCE 700

#include "nr_daemon_core.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
	if (!err || cap == 0) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, cap, fmt, ap);
	va_end(ap);
}

void nr_copy_cut(char *dst, size_t cap, const char *src)
{
	if (!dst || cap == 0) return;
	size_t n = src ? strlen(src) : 0;
	if (n >= cap) n = cap - 1;
	if (n) memcpy(dst, src, n);
	dst[n] = '\0';
}

/* ============================================================================
 * SHA-256 (FIPS 180-4)
 * ========================================================================== */

static uint32_t rotr32(uint32_t x, uint32_t n)
{
	return (x >> n) | (x << (32u - n));
}

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
	static const uint32_t k[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
		0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
		0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
		0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
		0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
		0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
		0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
		0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
		0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
	};
	uint32_t w[64];
	for (int i = 0; i < 16; ++i) {
		w[i] = ((uint32_t)block[i * 4 + 0] << 24) |
		       ((uint32_t)block[i * 4 + 1] << 16) |
		       ((uint32_t)block[i * 4 + 2] << 8) |
		       ((uint32_t)block[i * 4 + 3]);
	}
	for (int i = 16; i < 64; ++i) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
	uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
	for (int i = 0; i < 64; ++i) {
		uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + k[i] + w[i];
		uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void nr_sha256_hex(const uint8_t *data, size_t len, char out_hex[65])
{
	uint32_t state[8] = {
		0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
	};
	uint8_t block[64];
	size_t off = 0;
	while (len - off >= 64) {
		sha256_transform(state, data + off);
		off += 64;
	}
	size_t rem = len - off;
	memset(block, 0, sizeof(block));
	if (rem > 0) memcpy(block, data + off, rem);
	block[rem] = 0x80u;
	if (rem >= 56) {
		sha256_transform(state, block);
		memset(block, 0, sizeof(block));
	}
	uint64_t bitlen = (uint64_t)len * 8ull;
	for (int i = 0; i < 8; ++i) {
		block[56 + i] = (uint8_t)((bitlen >> ((7 - i) * 8)) & 0xFFu);
	}
	sha256_transform(state, block);
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < 8; ++i) {
		for (int n = 0; n < 8; ++n) {
			out_hex[i * 8 + n] = hex[(state[i] >> ((7 - n) * 4)) & 0xFu];
		}
	}
	out_hex[64] = '\0';
}

/* ============================================================================
 * Endpoint normalization & exclusive ownership
 * ========================================================================== */

int nr_endpoint_normalize(const char *endpoint, char *out, size_t cap)
{
	if (!endpoint || !*endpoint || !out || cap < 4) return -1;
#ifdef _WIN32
	int wlen = MultiByteToWideChar(CP_UTF8, 0, endpoint, -1, NULL, 0);
	if (wlen <= 0) return -1;
	wchar_t *wsrc = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
	wchar_t *wdst = (wchar_t *)malloc((size_t)(wlen * 2 + 1) * sizeof(wchar_t));
	if (!wsrc || !wdst) { free(wsrc); free(wdst); return -1; }
	MultiByteToWideChar(CP_UTF8, 0, endpoint, -1, wsrc, wlen);
	int mapped = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
				   wsrc, -1, wdst, wlen * 2 + 1, NULL, NULL, 0);
	int rc = -1;
	if (mapped > 0) {
		int n = WideCharToMultiByte(CP_UTF8, 0, wdst, -1, out, (int)cap, NULL, NULL);
		if (n > 0) rc = 0;
	}
	free(wsrc);
	free(wdst);
	return rc;
#else
	/* As nr_daemon_owner keys it, os.path.realpath(os.path.abspath(endpoint)): the path made
	 * absolute and normalised as text first (empty and '.' parts dropped, '..' taking the part
	 * before it, so no trailing slash), then its longest leading part that exists resolved,
	 * and the rest, which cannot exist, kept as written. A dangling link at the end, which
	 * Python follows, stays as written here. */
	char abs_buf[PATH_MAX];
	if (endpoint[0] == '/') {
		if (snprintf(abs_buf, sizeof(abs_buf), "%s", endpoint) >= (int)sizeof(abs_buf))
			return -1;
	} else {
		char cwd[PATH_MAX];
		if (!getcwd(cwd, sizeof(cwd))) return -1;
		if (snprintf(abs_buf, sizeof(abs_buf), "%s/%s", cwd, endpoint) >= (int)sizeof(abs_buf))
			return -1;
	}
	char norm[PATH_MAX];
	size_t n = 0;
	for (const char *p = abs_buf; *p;) {
		while (*p == '/') p++;
		const char *part = p;
		while (*p && *p != '/') p++;
		size_t len = (size_t)(p - part);
		if (len == 0 || (len == 1 && part[0] == '.')) continue;
		if (len == 2 && part[0] == '.' && part[1] == '.') {
			while (n > 0 && norm[n - 1] != '/') n--;
			if (n > 0) n--;
			continue;
		}
		if (n + 1 + len >= sizeof(norm)) return -1;
		norm[n++] = '/';
		memcpy(norm + n, part, len);
		n += len;
	}
	norm[n] = '\0';
	char rp[PATH_MAX];
	size_t end = n;
	for (;;) {
		char kept = norm[end];
		norm[end] = '\0';
		int found = realpath(end ? norm : "/", rp) != NULL;
		norm[end] = kept;
		if (found) break;
		if (end == 0) return snprintf(out, cap, "%s", n ? norm : "/") < (int)cap ? 0 : -1;
		while (end > 0 && norm[end - 1] != '/') end--;
		if (end > 0) end--;
	}
	const char *rest = norm + end;
	if (strcmp(rp, "/") == 0)
		return snprintf(out, cap, "%s", *rest ? rest : "/") < (int)cap ? 0 : -1;
	return snprintf(out, cap, "%s%s", rp, rest) < (int)cap ? 0 : -1;
#endif
}

int nr_endpoint_key(const char *endpoint, char out_hex[65])
{
	char norm[1024];
	if (nr_endpoint_normalize(endpoint, norm, sizeof(norm)) != 0) return -1;
	nr_sha256_hex((const uint8_t *)norm, strlen(norm), out_hex);
	return 0;
}

int nr_endpoint_mutex_name(const char *endpoint, char *out, size_t cap)
{
	char key[65];
	if (nr_endpoint_key(endpoint, key) != 0) return -1;
	return snprintf(out, cap, "Global\\DLSS-NR-owner-v1-%s", key) < (int)cap ? 0 : -1;
}

int nr_endpoint_owner_init(struct nr_endpoint_owner *own, const char *endpoint,
			   char *err, size_t err_cap)
{
	if (!own || !endpoint || !*endpoint) {
		set_err(err, err_cap, "daemon endpoint must be a nonempty path");
		return -1;
	}
	memset(own, 0, sizeof(*own));
#ifndef _WIN32
	own->fd = -1;
#endif
	if (snprintf(own->endpoint, sizeof(own->endpoint), "%s", endpoint) >= (int)sizeof(own->endpoint) ||
	    nr_endpoint_normalize(endpoint, own->canonical, sizeof(own->canonical)) != 0) {
		set_err(err, err_cap, "daemon endpoint path too long");
		return -1;
	}
	nr_sha256_hex((const uint8_t *)own->canonical, strlen(own->canonical), own->key);
#ifdef _WIN32
	snprintf(own->lock_name, sizeof(own->lock_name), "Global\\DLSS-NR-owner-v1-%s", own->key);
#else
	if (snprintf(own->lock_name, sizeof(own->lock_name), "%s.nr-owner.lock",
		     own->canonical) >= (int)sizeof(own->lock_name)) {
		set_err(err, err_cap, "lock path too long");
		return -1;
	}
#endif
	return 0;
}

int nr_endpoint_owner_acquire(struct nr_endpoint_owner *own, char *err, size_t err_cap)
{
	if (!own) return -1;
	if (own->owned) return 1;
#ifdef _WIN32
	wchar_t wname[256];
	if (!MultiByteToWideChar(CP_UTF8, 0, own->lock_name, -1, wname,
				 (int)(sizeof(wname) / sizeof(wname[0])))) {
		set_err(err, err_cap, "mutex name conversion failed");
		return -1;
	}
	HANDLE h = CreateMutexW(NULL, FALSE, wname);
	if (!h) {
		set_err(err, err_cap, "CreateMutexW failed (%lu)", (unsigned long)GetLastError());
		return -1;
	}
	DWORD wait = WaitForSingleObject(h, 0);
	if (wait == WAIT_TIMEOUT) {
		CloseHandle(h);
		return 0;
	}
	if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
		DWORD e = GetLastError();
		CloseHandle(h);
		set_err(err, err_cap, "WaitForSingleObject failed (%lu)", (unsigned long)e);
		return -1;
	}
	own->abandoned = (wait == WAIT_ABANDONED) ? 1 : 0;
	own->handle = h;
	own->owned = 1;
	return 1;
#else
	int flags = O_CREAT | O_RDWR;
#ifdef O_CLOEXEC
	flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
	flags |= O_NOFOLLOW;
#endif
	int fd = open(own->lock_name, flags, 0600);
	if (fd < 0) {
		set_err(err, err_cap, "open(%s): %s", own->lock_name, strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		int e = errno;
		close(fd);
		if (e == EACCES || e == EAGAIN || e == EWOULDBLOCK) return 0;
		set_err(err, err_cap, "flock(%s): %s", own->lock_name, strerror(e));
		return -1;
	}
	own->fd = fd;
	own->owned = 1;
	return 1;
#endif
}

void nr_endpoint_owner_release(struct nr_endpoint_owner *own)
{
	if (!own || !own->owned) return;
#ifdef _WIN32
	if (own->handle) {
		ReleaseMutex((HANDLE)own->handle);
		CloseHandle((HANDLE)own->handle);
		own->handle = NULL;
	}
#else
	if (own->fd >= 0) {
		flock(own->fd, LOCK_UN);
		close(own->fd);
		own->fd = -1;
	}
#endif
	own->owned = 0;
}

/* ============================================================================
 * Settings Watcher (minimal JSON object parser + settled stamp polling)
 * ========================================================================== */

#define NR_SETTLED_NS 5000000000LL

static const char *skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
	return p;
}

static int parse_json_string(const char **pp, const char *end, char *out, size_t cap)
{
	const char *p = *pp;
	if (p >= end || *p != '"') return -1;
	p++;
	size_t w = 0;
	while (p < end) {
		unsigned char ch = (unsigned char)*p++;
		if (ch == '"') {
			if (out && cap > 0) out[w < cap ? w : cap - 1] = '\0';
			*pp = p;
			return 0;
		}
		if (ch < 0x20u) return -1;
		if (ch == '\\') {
			if (p >= end) return -1;
			char esc = *p++;
			if (esc == '"' || esc == '\\' || esc == '/') ch = (unsigned char)esc;
			else if (esc == 'b') ch = '\b';
			else if (esc == 'f') ch = '\f';
			else if (esc == 'n') ch = '\n';
			else if (esc == 'r') ch = '\r';
			else if (esc == 't') ch = '\t';
			else if (esc == 'u') {
				if (end - p < 4) return -1;
				unsigned cp = 0;
				for (int i = 0; i < 4; ++i) {
					char h = p[i];
					cp <<= 4;
					if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
					else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
					else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
					else return -1;
				}
				p += 4;
				/* Emit ASCII / replacement cleanly; profile/preset names are ASCII */
				if (cp < 0x80u) ch = (unsigned char)cp;
				else {
					if (out && cap > 0) {
						if (cp < 0x800u && w + 2 < cap) {
							out[w++] = (char)(0xC0u | (cp >> 6));
							out[w++] = (char)(0x80u | (cp & 0x3Fu));
						} else if (w + 3 < cap) {
							out[w++] = (char)(0xE0u | (cp >> 12));
							out[w++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
							out[w++] = (char)(0x80u | (cp & 0x3Fu));
						}
					}
					continue;
				}
			} else {
				return -1;
			}
		}
		if (out && cap > 0 && w + 1 < cap) out[w++] = (char)ch;
	}
	return -1;
}

static int skip_json_value(const char **pp, const char *end, int depth)
{
	if (depth > 32) return -1;
	const char *p = skip_ws(*pp, end);
	if (p >= end) return -1;
	if (*p == '"') return parse_json_string(&p, end, NULL, 0) == 0 ? (*pp = p, 0) : -1;
	if (*p == '{' || *p == '[') {
		char close_ch = (*p == '{') ? '}' : ']';
		p = skip_ws(p + 1, end);
		if (p < end && *p == close_ch) { *pp = p + 1; return 0; }
		for (;;) {
			p = skip_ws(p, end);
			if (close_ch == '}') {
				if (parse_json_string(&p, end, NULL, 0) != 0) return -1;
				p = skip_ws(p, end);
				if (p >= end || *p != ':') return -1;
				p++;
			}
			if (skip_json_value(&p, end, depth + 1) != 0) return -1;
			p = skip_ws(p, end);
			if (p < end && *p == ',') { p++; continue; }
			if (p < end && *p == close_ch) { *pp = p + 1; return 0; }
			return -1;
		}
	}
	if (end - p >= 4 && memcmp(p, "true", 4) == 0) { *pp = p + 4; return 0; }
	if (end - p >= 5 && memcmp(p, "false", 5) == 0) { *pp = p + 5; return 0; }
	if (end - p >= 4 && memcmp(p, "null", 4) == 0) { *pp = p + 4; return 0; }
	/* number */
	char buf[128];
	size_t n = 0;
	while (p < end && *p != ',' && *p != '}' && *p != ']' &&
	       !isspace((unsigned char)*p) && n + 1 < sizeof(buf)) {
		buf[n++] = *p++;
	}
	if (n == 0) return -1;
	buf[n] = '\0';
	char *eptr = NULL;
	(void)strtod(buf, &eptr);
	if (!eptr || *eptr != '\0') return -1;
	*pp = p;
	return 0;
}

static void reset_parsed_fields(struct nr_settings_file_state *st)
{
	st->has_values = 0;
	st->has_profile = 0; st->profile[0] = '\0';
	st->has_intensity = 0;
	st->has_detail = 0;
	st->has_colour = 0;
	st->has_render_scale = 0;
	st->has_temporal = 0;
	st->has_cut_limit = 0;
	st->has_hold = 0;
	st->has_release = 0;
	st->has_min_extent = 0;
	st->has_preset = 0; st->preset = '\0';
	st->has_weights_key = 0;
	st->has_menu_pid = 0; st->menu_pid = 0;
	st->menu_confirmed = 0;
}

static int parse_number_token(const char **pp, const char *end, double *out, int *is_int_like)
{
	const char *p = *pp;
	char buf[128];
	size_t n = 0;
	int dot_or_exp = 0;
	while (p < end && *p != ',' && *p != '}' && *p != ']' &&
	       !isspace((unsigned char)*p)) {
		if (*p == '.' || *p == 'e' || *p == 'E') dot_or_exp = 1;
		if (n + 1 < sizeof(buf)) buf[n++] = *p;
		p++;
	}
	if (n == 0 || n + 1 >= sizeof(buf)) return -1;
	buf[n] = '\0';
	char *eptr = NULL;
	double v = strtod(buf, &eptr);
	if (!eptr || *eptr != '\0') return -1;
	*pp = p;
	*out = v;
	if (is_int_like) *is_int_like = !dot_or_exp;
	return 0;
}

int nr_parse_settings_json(const char *raw, size_t len,
			   struct nr_settings_file_state *out,
			   const char *source_name, int quiet)
{
	reset_parsed_fields(out);
	const char *p = skip_ws(raw, raw + len);
	const char *end = raw + len;
	if (p >= end || *p != '{') {
		if (!quiet) printf("settings (%s): expected a JSON object; keeping the current ones\n",
				   source_name);
		if (!quiet) fflush(stdout);
		return -1;
	}
	p = skip_ws(p + 1, end);
	out->has_values = 1;
	if (p < end && *p == '}') {
		p = skip_ws(p + 1, end);
		return p == end ? 0 : -1;
	}
	for (;;) {
		p = skip_ws(p, end);
		char key[64];
		if (parse_json_string(&p, end, key, sizeof(key)) != 0) goto bad_json;
		p = skip_ws(p, end);
		if (p >= end || *p != ':') goto bad_json;
		p = skip_ws(p + 1, end);
		if (p >= end) goto bad_json;

		if (strcmp(key, "profile") == 0) {
			if (*p != '"') {
				if (skip_json_value(&p, end, 0) != 0) goto bad_json;
				if (!quiet) { printf("settings: no profile (non-string)\n"); fflush(stdout); }
			} else {
				char val[64];
				if (parse_json_string(&p, end, val, sizeof(val)) != 0) goto bad_json;
				if (nr_profile_find(val)) {
					out->has_profile = 1;
					nr_copy_cut(out->profile, sizeof(out->profile), val);
				} else if (!quiet) {
					printf("settings: no profile '%s'\n", val);
					fflush(stdout);
				}
			}
		} else if (strcmp(key, "preset") == 0) {
			if (*p == '"') {
				char val[32];
				if (parse_json_string(&p, end, val, sizeof(val)) != 0) goto bad_json;
				if (strcmp(val, "A") == 0 || strcmp(val, "B") == 0) {
					out->has_preset = 1;
					out->preset = val[0];
				}
			} else {
				if (skip_json_value(&p, end, 0) != 0) goto bad_json;
			}
		} else if (strcmp(key, "weights") == 0) {
			if (skip_json_value(&p, end, 0) != 0) goto bad_json;
			out->has_weights_key = 1;
		} else if (strcmp(key, "menu_confirmed") == 0) {
			if (end - p >= 4 && memcmp(p, "true", 4) == 0) {
				out->menu_confirmed = 1;
				p += 4;
			} else if (end - p >= 5 && memcmp(p, "false", 5) == 0) {
				out->menu_confirmed = 0;
				p += 5;
			} else {
				double num = 0.0;
				if (parse_number_token(&p, end, &num, NULL) == 0) {
					out->menu_confirmed = (num != 0.0) ? 1 : 0;
				} else if (skip_json_value(&p, end, 0) != 0) {
					goto bad_json;
				}
			}
		} else if (strcmp(key, "menu_pid") == 0) {
			double num = 0.0;
			int int_like = 0;
			if ((*p == '-' || isdigit((unsigned char)*p)) &&
			    parse_number_token(&p, end, &num, &int_like) == 0) {
				if (int_like && isfinite(num) && num > 0.0 && num < 4294967296.0) {
					out->has_menu_pid = 1;
					out->menu_pid = (int64_t)num;
				}
			} else {
				if (skip_json_value(&p, end, 0) != 0) goto bad_json;
			}
		} else if (strcmp(key, "intensity") == 0 ||
			   strcmp(key, "detail_strength") == 0 ||
			   strcmp(key, "colour_strength") == 0 ||
			   strcmp(key, "render_scale") == 0 ||
			   strcmp(key, "temporal") == 0 ||
			   strcmp(key, "cut_limit") == 0 ||
			   strcmp(key, "hold") == 0 ||
			   strcmp(key, "release") == 0 ||
			   strcmp(key, "min_extent") == 0) {
			double v = 0.0;
			if ((*p != '-' && !isdigit((unsigned char)*p)) ||
			    parse_number_token(&p, end, &v, NULL) != 0) {
				if (skip_json_value(&p, end, 0) != 0) goto bad_json;
				if (!quiet) { printf("settings: %s is not a number\n", key); fflush(stdout); }
			} else if (!isfinite(v)) {
				if (!quiet) { printf("settings: %s must be finite\n", key); fflush(stdout); }
			} else if (strcmp(key, "render_scale") == 0) {
				if (v >= 0.05 && v <= 1.0) { out->has_render_scale = 1; out->render_scale = (float)v; }
				else if (!quiet) { printf("settings: render_scale must be between 0.05 and 1\n"); fflush(stdout); }
			} else if (strcmp(key, "temporal") == 0 ||
				   strcmp(key, "cut_limit") == 0 ||
				   strcmp(key, "hold") == 0) {
				if (v >= 0.0 && v <= 1.0) {
					if (strcmp(key, "temporal") == 0) { out->has_temporal = 1; out->temporal = (float)v; }
					else if (strcmp(key, "cut_limit") == 0) { out->has_cut_limit = 1; out->cut_limit = (float)v; }
					else { out->has_hold = 1; out->hold = (float)v; }
				} else if (!quiet) {
					printf("settings: %s must be between 0 and 1\n", key);
					fflush(stdout);
				}
			} else if (strcmp(key, "release") == 0) {
				if (v >= 0.0 && v <= 255.0) { out->has_release = 1; out->release = (float)v; }
				else if (!quiet) { printf("settings: release must be between 0 and 255\n"); fflush(stdout); }
			} else if (strcmp(key, "min_extent") == 0) {
				if (v >= 128.0 && v <= 4096.0) { out->has_min_extent = 1; out->min_extent = (int)v; }
				else if (!quiet) { printf("settings: min_extent must be between 128 and 4096\n"); fflush(stdout); }
			} else {
				if (v >= 0.0 && v <= 2.0) {
					if (strcmp(key, "intensity") == 0) { out->has_intensity = 1; out->intensity = (float)v; }
					else if (strcmp(key, "detail_strength") == 0) { out->has_detail = 1; out->detail_strength = (float)v; }
					else { out->has_colour = 1; out->colour_strength = (float)v; }
				} else if (!quiet) {
					printf("settings: %s must be between 0 and 2\n", key);
					fflush(stdout);
				}
			}
		} else {
			if (skip_json_value(&p, end, 0) != 0) goto bad_json;
		}

		p = skip_ws(p, end);
		if (p < end && *p == ',') { p++; continue; }
		if (p < end && *p == '}') {
			p = skip_ws(p + 1, end);
			if (p == end) return 0;
			goto bad_json;
		}
		goto bad_json;
	}

bad_json:
	reset_parsed_fields(out);
	out->has_values = 1; /* valid file read -> empty overlay */
	if (!quiet) {
		printf("settings (%s): invalid JSON; keeping the current ones\n", source_name);
		fflush(stdout);
	}
	return -1;
}

static int file_stat_ns(const char *path, int64_t *out_mtime_ns, int64_t *out_now_ns)
{
#ifdef _WIN32
	wchar_t wpath[1024];
	if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024)) return -1;
	WIN32_FILE_ATTRIBUTE_DATA attr;
	if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &attr)) return -1;
	uint64_t mft = ((uint64_t)attr.ftLastWriteTime.dwHighDateTime << 32) |
		       (uint64_t)attr.ftLastWriteTime.dwLowDateTime;
	FILETIME now_ft;
	GetSystemTimeAsFileTime(&now_ft);
	uint64_t nft = ((uint64_t)now_ft.dwHighDateTime << 32) | (uint64_t)now_ft.dwLowDateTime;
	*out_mtime_ns = (int64_t)(mft - 116444736000000000ULL) * 100LL;
	*out_now_ns = (int64_t)(nft - 116444736000000000ULL) * 100LL;
	return 0;
#else
	struct stat st;
	if (stat(path, &st) != 0) return -1;
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
#ifdef __APPLE__
	*out_mtime_ns = (int64_t)st.st_mtimespec.tv_sec * 1000000000LL + (int64_t)st.st_mtimespec.tv_nsec;
#else
	*out_mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
#endif
	*out_now_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
	return 0;
#endif
}

static int owner_pid_alive(int has_pid, int64_t pid)
{
	if (!has_pid || pid <= 0) return 0;
#ifdef _WIN32
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
	if (!h) return 0;
	DWORD code = 0;
	int alive = 1;
	if (GetExitCodeProcess(h, &code)) alive = (code == STILL_ACTIVE);
	CloseHandle(h);
	return alive;
#else
	if (kill((pid_t)pid, 0) == 0) return 1;
	return errno != ESRCH;
#endif
}

static int read_all_bytes(const char *path, char **out_buf, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
	long sz = ftell(f);
	if (sz < 0 || sz > 1048576L || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
	char *buf = (char *)malloc((size_t)sz + 1u);
	if (!buf) { fclose(f); return -1; }
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	if (n != (size_t)sz) { free(buf); return -1; }
	buf[n] = '\0';
	*out_buf = buf;
	*out_len = n;
	return 0;
}

/* Returns: 0 = no change, 1 = updated parsed fields, 2 = file gone */
static int poll_settings_file(struct nr_settings_file_state *st, const char *source,
			      int report_gone, int quiet)
{
	if (!st->has_path) return 0;
	int64_t mtime_ns = 0, now_ns = 0;
	if (file_stat_ns(st->path, &mtime_ns, &now_ns) != 0) {
		int was = st->has_stamp || st->has_values;
		st->has_stamp = 0;
		st->stamp_ns = 0;
		st->settled = 0;
		free(st->last_bytes);
		st->last_bytes = NULL;
		st->last_len = 0;
		reset_parsed_fields(st);
		(void)report_gone;
		return was ? 2 : 0;
	}
	int same_stamp = (st->has_stamp && st->stamp_ns == mtime_ns);
	st->has_stamp = 1;
	st->stamp_ns = mtime_ns;
	if (same_stamp && st->settled) return 0;

	char *raw = NULL;
	size_t raw_len = 0;
	if (read_all_bytes(st->path, &raw, &raw_len) != 0) return 0;
	st->settled = (now_ns - mtime_ns > NR_SETTLED_NS) ? 1 : 0;
	if (same_stamp && st->last_bytes && st->last_len == raw_len &&
	    memcmp(st->last_bytes, raw, raw_len) == 0) {
		free(raw);
		return 0;
	}
	free(st->last_bytes);
	st->last_bytes = raw;
	st->last_len = raw_len;
	nr_parse_settings_json(raw, raw_len, st, source, quiet);
	return 1;
}

void nr_settings_watcher_init(struct nr_settings_watcher *sw,
			      const struct nr_live_settings *defaults,
			      char default_preset, const char *settings_path)
{
	memset(sw, 0, sizeof(*sw));
	if (defaults) sw->defaults = *defaults;
	else nr_live_settings_default(&sw->defaults);
	sw->live = sw->defaults;
	sw->default_preset = (default_preset == 'B') ? 'B' : 'A';
	sw->preset = sw->default_preset;
	if (settings_path && *settings_path) {
		sw->saved.has_path = 1;
		snprintf(sw->saved.path, sizeof(sw->saved.path), "%s", settings_path);
		sw->preview.has_path = 1;
		snprintf(sw->preview.path, sizeof(sw->preview.path), "%s.live", settings_path);
	}
}

void nr_settings_watcher_free(struct nr_settings_watcher *sw)
{
	if (!sw) return;
	free(sw->saved.last_bytes);
	free(sw->preview.last_bytes);
	sw->saved.last_bytes = NULL;
	sw->preview.last_bytes = NULL;
}

int nr_settings_watcher_refresh(struct nr_settings_watcher *sw, int quiet)
{
	if (!sw) return 0;
	int r_saved = poll_settings_file(&sw->saved, "saved", 0, quiet);
	int r_prev = poll_settings_file(&sw->preview, "preview", 1, quiet);
	int active_died = 0;
	if (r_prev == 0 && sw->has_active_preview && !sw->active_preview.menu_confirmed &&
	    !owner_pid_alive(sw->active_preview.has_menu_pid, sw->active_preview.menu_pid)) {
		active_died = 1;
	}
	if (r_saved == 0 && r_prev == 0 && !active_died) return 0;

	if (r_prev == 2) {
		sw->has_active_preview = 0;
		reset_parsed_fields(&sw->active_preview);
	} else if (r_prev == 1) {
		sw->active_preview = sw->preview;
		sw->active_preview.last_bytes = NULL;
		sw->active_preview.last_len = 0;
		sw->has_active_preview = 1;
	}

	if (sw->has_active_preview) {
		int alive = owner_pid_alive(sw->active_preview.has_menu_pid,
					    sw->active_preview.menu_pid);
		if (!alive && !sw->active_preview.menu_confirmed) {
			sw->has_active_preview = 0;
			reset_parsed_fields(&sw->active_preview);
		}
	}

	struct nr_live_settings merged = sw->defaults;
	const struct nr_settings_file_state *layers[2] = {
		sw->saved.has_values ? &sw->saved : NULL,
		sw->has_active_preview && sw->active_preview.has_values ? &sw->active_preview : NULL
	};
	for (int i = 0; i < 2; ++i) {
		const struct nr_settings_file_state *L = layers[i];
		if (!L) continue;
		if (L->has_weights_key && !sw->said_weights_gone) {
			sw->said_weights_gone = 1;
			if (!quiet) {
				printf("settings: 'weights' is no longer a knob; %c runs (NR_PRESET decides)\n",
				       sw->preset);
				fflush(stdout);
			}
		}
		if (L->has_profile) snprintf(merged.profile, sizeof(merged.profile), "%s", L->profile);
		if (L->has_intensity) merged.intensity = L->intensity;
		if (L->has_detail) merged.detail_strength = L->detail_strength;
		if (L->has_colour) merged.colour_strength = L->colour_strength;
		if (L->has_render_scale) merged.render_scale = L->render_scale;
		if (L->has_temporal) merged.temporal = L->temporal;
		if (L->has_cut_limit) merged.cut_limit = L->cut_limit;
		if (L->has_hold) merged.hold = L->hold;
		if (L->has_release) merged.release = L->release;
		if (L->has_min_extent) merged.min_extent = L->min_extent;
	}

	int any_changed = 0;
	char msg[512] = "";
	size_t moff = 0;
#define LOG_CHG(fmt, ...) do { \
	if (moff > 0 && moff + 2 < sizeof(msg)) moff += (size_t)snprintf(msg + moff, sizeof(msg) - moff, ", "); \
	moff += (size_t)snprintf(msg + moff, sizeof(msg) - moff, fmt, __VA_ARGS__); \
	any_changed = 1; \
} while (0)

	if (strcmp(sw->live.profile, merged.profile) != 0) LOG_CHG("profile=%s", merged.profile);
	if (sw->live.intensity != merged.intensity) LOG_CHG("intensity=%g", merged.intensity);
	if (sw->live.detail_strength != merged.detail_strength) LOG_CHG("detail_strength=%g", merged.detail_strength);
	if (sw->live.colour_strength != merged.colour_strength) LOG_CHG("colour_strength=%g", merged.colour_strength);
	if (sw->live.render_scale != merged.render_scale) LOG_CHG("render_scale=%g", merged.render_scale);
	if (sw->live.temporal != merged.temporal) LOG_CHG("temporal=%g", merged.temporal);
	if (sw->live.cut_limit != merged.cut_limit) LOG_CHG("cut_limit=%g", merged.cut_limit);
	if (sw->live.hold != merged.hold) LOG_CHG("hold=%g", merged.hold);
	if (sw->live.release != merged.release) LOG_CHG("release=%g", merged.release);
	if (sw->live.min_extent != merged.min_extent) LOG_CHG("min_extent=%d", merged.min_extent);
#undef LOG_CHG

	sw->live = merged;
	if (any_changed && !quiet) {
		const char *src = (sw->has_active_preview && r_prev == 1) ? "preview" : "saved";
		printf("settings (%s): %s\n", src, msg);
		fflush(stdout);
	}

	char wanted_preset = sw->default_preset;
	if (sw->saved.has_values && sw->saved.has_preset &&
	    (sw->saved.preset == 'A' || sw->saved.preset == 'B')) {
		wanted_preset = sw->saved.preset;
	}
	if (sw->has_active_preview && sw->active_preview.has_preset &&
	    (sw->active_preview.preset == 'A' || sw->active_preview.preset == 'B') &&
	    (sw->active_preview.menu_confirmed ||
	     owner_pid_alive(sw->active_preview.has_menu_pid, sw->active_preview.menu_pid))) {
		wanted_preset = sw->active_preview.preset;
	}
	if (wanted_preset != sw->preset) {
		sw->preset = wanted_preset;
		any_changed = 1;
		if (!quiet) {
			printf("settings: network preset %c%s\n", wanted_preset,
			       (sw->has_active_preview && sw->active_preview.has_preset) ? " (from the panel)" : "");
			fflush(stdout);
		}
	}
	return any_changed;
}

int nr_settings_watcher_settled_stamps(const struct nr_settings_watcher *sw,
				       const char *out_paths[2], int64_t out_stamps[2])
{
	const struct nr_settings_file_state *arr[2] = { &sw->saved, &sw->preview };
	for (int i = 0; i < 2; ++i) {
		if (arr[i]->has_path && arr[i]->has_stamp && !arr[i]->settled) return 0;
		out_paths[i] = arr[i]->has_path ? arr[i]->path : NULL;
		out_stamps[i] = (arr[i]->has_path && arr[i]->has_stamp) ? arr[i]->stamp_ns : -1;
	}
	return 1;
}

/* ============================================================================
 * Wire Packet Validation (nr_gpu_transport.unpack_packet parity)
 * ========================================================================== */

uint64_t nr_gpu_motion_from(const struct nr_gpu_packet *pkt)
{
	uint64_t v = 0ULL;
	for (int i = 0; i < 8; ++i) v |= ((uint64_t)pkt->driver_uuid[i]) << (i * 8);
	return v;
}

int nr_gpu_tells_resets(const struct nr_gpu_packet *pkt)
{
	return (pkt->driver_uuid[8] & 2u) != 0u;
}

int nr_gpu_reset_at(const struct nr_gpu_packet *pkt)
{
	return (pkt->driver_uuid[8] & 1u) != 0u;
}

int nr_gpu_shrunk(const struct nr_gpu_packet *pkt)
{
	return (pkt->driver_uuid[8] & 4u) != 0u;
}

int nr_gpu_carries_motion(const struct nr_gpu_packet *pkt)
{
	return pkt->input_alloc >= pkt->bytes + NR_GPU_MOTION_BYTES(pkt->width, pkt->height);
}

int nr_gpu_packet_validate(const struct nr_gpu_header *hdr,
			   const struct nr_gpu_packet *pkt,
			   char *err, size_t err_cap)
{
	if (!hdr || !pkt || hdr->magic != NR_GPU_MAGIC) {
		set_err(err, err_cap, "unexpected GPU magic");
		return -1;
	}
	if (pkt->action > NR_GPU_RELEASE ||
	    (pkt->version != NR_GPU_VERSION &&
	     pkt->version != NR_GPU_FENCED_VERSION &&
	     pkt->version != NR_GPU_D3D12_VERSION) ||
	    pkt->session == 0ULL) {
		set_err(err, err_cap, "unsupported GPU protocol action/version/session");
		return -1;
	}
	if (pkt->width != hdr->width || pkt->height != hdr->height || pkt->format != hdr->format) {
		set_err(err, err_cap, "GPU control header and packet geometry disagree");
		return -1;
	}
	if (hdr->width < 1u || hdr->height < 1u ||
	    pkt->bytes != (uint64_t)hdr->width * (uint64_t)hdr->height * 4ull) {
		set_err(err, err_cap, "GPU control extent or byte count is invalid");
		return -1;
	}
	/* The formats the layer's GPU bridge and the D3D12 proxies share (nr_gpu_bridge_configure):
	 * eight-bit RGBA and BGRA. A2B10G10R10 and an interface mask come as host frames. */
	if (hdr->format != NR_VK_FORMAT_R8G8B8A8_UNORM && hdr->format != NR_VK_FORMAT_R8G8B8A8_SRGB &&
	    hdr->format != NR_VK_FORMAT_B8G8R8A8_UNORM && hdr->format != NR_VK_FORMAT_B8G8R8A8_SRGB) {
		set_err(err, err_cap, "GPU transport supports SDR RGBA/BGRA only");
		return -1;
	}
	uint64_t max_alloc = 1ULL << 30;
	if (pkt->input_alloc < pkt->bytes || pkt->input_alloc > max_alloc ||
	    pkt->output_alloc < pkt->bytes || pkt->output_alloc > max_alloc) {
		set_err(err, err_cap, "invalid GPU allocation size");
		return -1;
	}
	if (pkt->input_memory_type >= 32u || pkt->output_memory_type >= 32u) {
		set_err(err, err_cap, "invalid GPU memory type index");
		return -1;
	}
	if (pkt->pid == 0u || pkt->input_memory == 0ULL || pkt->output_memory == 0ULL) {
		set_err(err, err_cap, "GPU control request lacks process/handles");
		return -1;
	}
	if (pkt->version == NR_GPU_VERSION && (pkt->ready_sem == 0ULL || pkt->done_sem == 0ULL)) {
		set_err(err, err_cap, "GPU semaphore protocol requires ready/done handles");
		return -1;
	}
	if (pkt->version == NR_GPU_FENCED_VERSION && (pkt->ready_sem != 0ULL || pkt->done_sem != 0ULL)) {
		set_err(err, err_cap, "GPU fence protocol must not carry semaphore handles");
		return -1;
	}
	if (pkt->input_memory == pkt->output_memory ||
	    (pkt->version == NR_GPU_VERSION && pkt->ready_sem == pkt->done_sem)) {
		set_err(err, err_cap, "GPU input/output resources must be distinct");
		return -1;
	}
	if (pkt->version == NR_GPU_D3D12_VERSION) {
		if (pkt->output_alloc < pkt->bytes + sizeof(struct nr_gpu_stamp)) {
			set_err(err, err_cap, "D3D12 output buffer has no room for frame stamp");
			return -1;
		}
		if (pkt->input_memory_type != 0u || pkt->output_memory_type != 0u) {
			set_err(err, err_cap, "D3D12 buffers carry no Vulkan memory type");
			return -1;
		}
		if (pkt->ready_sem == 0ULL ||
		    pkt->ready_sem == pkt->input_memory || pkt->ready_sem == pkt->output_memory) {
			set_err(err, err_cap, "D3D12 protocol requires a shared fence of its own");
			return -1;
		}
		if ((pkt->action == NR_GPU_FRAME) != (pkt->done_sem != 0ULL) ||
		    pkt->done_sem >= (1ULL << 62)) {
			set_err(err, err_cap, "a D3D12 FRAME carries its fence value, and nothing else does");
			return -1;
		}
		for (int i = 8; i < 16; ++i) {
			if (pkt->device_uuid[i] != 0u) {
				set_err(err, err_cap, "D3D12 protocol names its adapter by LUID alone");
				return -1;
			}
		}
		for (int i = 9; i < 16; ++i) {
			if (pkt->driver_uuid[i] != 0u) {
				set_err(err, err_cap, "D3D12 protocol driver_uuid trailing bytes must be zero");
				return -1;
			}
		}
		uint8_t flags = pkt->driver_uuid[8];
		uint8_t reset_bits = (uint8_t)(flags & ~4u);
		if (reset_bits != 0u && reset_bits != 2u && reset_bits != 3u) {
			set_err(err, err_cap, "invalid D3D12 reset flags");
			return -1;
		}
		if (flags != 0u && pkt->action != NR_GPU_FRAME) {
			set_err(err, err_cap, "only a D3D12 FRAME tells its game's resets");
			return -1;
		}
		uint64_t before = nr_gpu_motion_from(pkt);
		if (before != 0ULL && (pkt->action != NR_GPU_FRAME || before >= pkt->done_sem)) {
			set_err(err, err_cap, "D3D12 motion must point to an earlier frame");
			return -1;
		}
		if (before != 0ULL && !nr_gpu_carries_motion(pkt)) {
			set_err(err, err_cap, "D3D12 FRAME names motion its input has no room for");
			return -1;
		}
	}
	return 0;
}

const char *nr_format_name(int vk_format)
{
	switch (vk_format) {
	case NR_VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
	case NR_VK_FORMAT_R8G8B8A8_SRGB:  return "R8G8B8A8_SRGB";
	case NR_VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
	case NR_VK_FORMAT_B8G8R8A8_SRGB:  return "B8G8R8A8_SRGB";
	case 64:                          return "A2B10G10R10_UNORM_PACK32";
	default:                          return "UNKNOWN";
	}
}

const char *nr_transport_name(uint32_t version)
{
	if (version == NR_GPU_D3D12_VERSION) return "gpu-shared-d3d12";
	if (version == NR_GPU_FENCED_VERSION) return "gpu-shared-fence";
	return "gpu-shared";
}

int nr_format_line_parts(const struct nr_frame_line *f, char *head, size_t head_cap,
			 char *middle, size_t middle_cap)
{
	int a = snprintf(head, head_cap, "%ux%u %s in ", f->width, f->height,
			 nr_format_name(f->vk_format));
	/* The letterbox's words, then the network; Python's `{:g}`: six significant digits, as C's %g. */
	char box[96] = "";
	if (f->rows_skipped || f->columns_skipped)
		snprintf(box, sizeof box, "letterbox %dpx of rows and %dpx of columns skipped  ",
			 f->rows_skipped, f->columns_skipped);
	int b = snprintf(middle, middle_cap, "%snetwork %dx%d scale %g transport=%s image prep=",
			 box, f->network_w, f->network_h, f->render_scale, f->transport);
	return (a < 0 || (size_t)a >= head_cap || b < 0 || (size_t)b >= middle_cap) ? -1 : 0;
}

int nr_format_frame_line(const struct nr_frame_line *f, char *out, size_t cap)
{
	char head[160], middle[224], change[32], left_alone[48];
	if (nr_format_line_parts(f, head, sizeof head, middle, sizeof middle) != 0) return -1;
	if (f->has_change) snprintf(change, sizeof change, "%.5f", f->change);
	else snprintf(change, sizeof change, "off");
	left_alone[0] = '\0';
	if (f->has_interface)
		snprintf(left_alone, sizeof left_alone, "  interface %.0f%% left alone",
			 100.0 * f->interface_share);
	int n = snprintf(out, cap,
			 "%s%.3fs  change %s%s  cut %.4f  gpu 0+%.0f+0ms  %s%.3fms compose=%.3fms "
			 "history=%s%s%s%s%s%s",
			 head, f->total_s, change, left_alone, f->cut, f->network_ms, middle, f->prep_ms,
			 f->compose_ms,
			 f->history ? (f->motion ? "moved" : "still") : "none",
			 f->game_reset ? " game-reset" : "",
			 f->cut_over ? " cut-over" : "",
			 f->shrunk ? " shrunk" : "",
			 f->joined ? " joined" : "",
			 f->in_c ? " c" : "");
	return (n < 0 || (size_t)n >= cap) ? -1 : n;
}
