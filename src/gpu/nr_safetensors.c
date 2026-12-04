/*
 * nr_safetensors.c — zero-dependency memory-mapped reader for logical .safetensors.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nr_safetensors.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
	if (!err || !cap) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(err, cap, fmt, ap);
	va_end(ap);
}

/* Exact IEEE-754 half <-> float conversion matching src/ref/nr_image.c. */
float nr_half_to_float(uint16_t h)
{
	uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
	uint32_t e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
	uint32_t bits;
	if (e == 0) {
		if (m == 0) {
			bits = sign;
		} else {
			uint32_t shift = 0;
			while (!(m & 0x400u)) { m <<= 1; shift++; }
			m &= 0x3ffu;
			bits = sign | ((113u - shift) << 23) | (m << 13);
		}
	} else if (e == 0x1fu) {
		bits = sign | 0x7f800000u | (m << 13);
	} else {
		bits = sign | ((e + 112u) << 23) | (m << 13);
	}
	float y;
	memcpy(&y, &bits, sizeof y);
	return y;
}

uint16_t nr_float_to_half(float x)
{
	uint32_t f;
	memcpy(&f, &x, sizeof f);
	uint32_t sign = (f >> 16) & 0x8000u, a = f & 0x7fffffffu;
	uint32_t normal = (a + 0x0fffu + ((a >> 13) & 1u)) & 0xffffe000u;
	float magnitude;
	memcpy(&magnitude, &a, sizeof a);
	float tiny = (magnitude + 0.5f) - 0.5f;
	uint32_t bits = a > 0x7f800000u ? 0x7e00u | ((a >> 13) & 0x1ffu)
		      : a >= 0x477ff000u ? 0x7c00u
		      : a >= 0x38800000u ? (normal >> 13) - 0x1c000u
		      : (uint32_t)(tiny * 16777216.0f);
	return (uint16_t)(bits | sign);
}

/* ---- Minimal safetensors JSON header parser ---- */

struct jcur {
	const char *p;
	const char *end;
	char *err;
	size_t err_cap;
};

static void jskip(struct jcur *c)
{
	while (c->p < c->end) {
		unsigned char ch = (unsigned char)*c->p;
		if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')
			c->p++;
		else
			break;
	}
}

static int jexpect(struct jcur *c, char ch)
{
	jskip(c);
	if (c->p >= c->end || *c->p != ch) {
		set_err(c->err, c->err_cap, "safetensors JSON: expected '%c'", ch);
		return -1;
	}
	c->p++;
	return 0;
}

static int hexval(char ch)
{
	if (ch >= '0' && ch <= '9') return ch - '0';
	if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
	return -1;
}

static int jparse_u16_hex(struct jcur *c, uint32_t *out)
{
	if (c->end - c->p < 4) return -1;
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		int d = hexval(c->p[i]);
		if (d < 0) return -1;
		v = (v << 4) | (uint32_t)d;
	}
	c->p += 4;
	*out = v;
	return 0;
}

static int append_utf8(char **buf, size_t *len, size_t *cap, uint32_t cp)
{
	char tmp[4];
	size_t n = 0;
	if (cp <= 0x7Fu) {
		tmp[0] = (char)cp;
		n = 1;
	} else if (cp <= 0x7FFu) {
		tmp[0] = (char)(0xC0u | (cp >> 6));
		tmp[1] = (char)(0x80u | (cp & 0x3Fu));
		n = 2;
	} else if (cp <= 0xFFFFu) {
		tmp[0] = (char)(0xE0u | (cp >> 12));
		tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		tmp[2] = (char)(0x80u | (cp & 0x3Fu));
		n = 3;
	} else {
		tmp[0] = (char)(0xF0u | (cp >> 18));
		tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
		tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		tmp[3] = (char)(0x80u | (cp & 0x3Fu));
		n = 4;
	}
	if (*len + n + 1 > *cap) {
		size_t ncap = *cap ? *cap * 2 : 64;
		while (ncap < *len + n + 1) ncap *= 2;
		char *nb = (char *)realloc(*buf, ncap);
		if (!nb) return -1;
		*buf = nb;
		*cap = ncap;
	}
	memcpy(*buf + *len, tmp, n);
	*len += n;
	return 0;
}

static char *jparse_string(struct jcur *c)
{
	if (jexpect(c, '"')) return NULL;
	size_t len = 0, cap = 64;
	char *buf = (char *)malloc(cap);
	if (!buf) { set_err(c->err, c->err_cap, "out of memory"); return NULL; }
	while (c->p < c->end) {
		unsigned char ch = (unsigned char)*c->p++;
		if (ch == '"') {
			buf[len] = '\0';
			return buf;
		}
		if (ch < 0x20) {
			free(buf);
			set_err(c->err, c->err_cap, "safetensors JSON: control char in string");
			return NULL;
		}
		if (ch == '\\') {
			if (c->p >= c->end) { free(buf); return NULL; }
			char esc = *c->p++;
			uint32_t cp = 0;
			switch (esc) {
			case '"': cp = '"'; break;
			case '\\': cp = '\\'; break;
			case '/': cp = '/'; break;
			case 'b': cp = '\b'; break;
			case 'f': cp = '\f'; break;
			case 'n': cp = '\n'; break;
			case 'r': cp = '\r'; break;
			case 't': cp = '\t'; break;
			case 'u': {
				uint32_t u1 = 0;
				if (jparse_u16_hex(c, &u1)) { free(buf); return NULL; }
				if (u1 >= 0xD800u && u1 <= 0xDBFFu && c->end - c->p >= 2 && c->p[0] == '\\' && c->p[1] == 'u') {
					c->p += 2;
					uint32_t u2 = 0;
					if (jparse_u16_hex(c, &u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
						free(buf);
						return NULL;
					}
					cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
				} else {
					cp = u1;
				}
				break;
			}
			default:
				free(buf);
				set_err(c->err, c->err_cap, "safetensors JSON: bad escape");
				return NULL;
			}
			if (append_utf8(&buf, &len, &cap, cp)) { free(buf); return NULL; }
		} else {
			if (len + 2 > cap) {
				size_t ncap = cap * 2;
				char *nb = (char *)realloc(buf, ncap);
				if (!nb) { free(buf); return NULL; }
				buf = nb;
				cap = ncap;
			}
			buf[len++] = (char)ch;
		}
	}
	free(buf);
	set_err(c->err, c->err_cap, "safetensors JSON: unterminated string");
	return NULL;
}

static int jparse_u64(struct jcur *c, uint64_t *out)
{
	jskip(c);
	if (c->p >= c->end || !isdigit((unsigned char)*c->p)) {
		set_err(c->err, c->err_cap, "safetensors JSON: expected integer");
		return -1;
	}
	uint64_t v = 0;
	if (*c->p == '0') {
		c->p++;
		if (c->p < c->end && isdigit((unsigned char)*c->p)) {
			set_err(c->err, c->err_cap, "safetensors JSON: leading zero");
			return -1;
		}
		*out = 0;
		return 0;
	}
	while (c->p < c->end && isdigit((unsigned char)*c->p)) {
		uint64_t d = (uint64_t)(*c->p - '0');
		if (v > (UINT64_MAX - d) / 10u) {
			set_err(c->err, c->err_cap, "safetensors JSON: integer overflow");
			return -1;
		}
		v = v * 10u + d;
		c->p++;
	}
	*out = v;
	return 0;
}

static int jskip_value(struct jcur *c);

static int jskip_array(struct jcur *c)
{
	if (jexpect(c, '[')) return -1;
	jskip(c);
	if (c->p < c->end && *c->p == ']') { c->p++; return 0; }
	for (;;) {
		if (jskip_value(c)) return -1;
		jskip(c);
		if (c->p >= c->end) return -1;
		if (*c->p == ']') { c->p++; return 0; }
		if (*c->p != ',') return -1;
		c->p++;
	}
}

static int jskip_object(struct jcur *c)
{
	if (jexpect(c, '{')) return -1;
	jskip(c);
	if (c->p < c->end && *c->p == '}') { c->p++; return 0; }
	for (;;) {
		char *k = jparse_string(c);
		if (!k) return -1;
		free(k);
		if (jexpect(c, ':') || jskip_value(c)) return -1;
		jskip(c);
		if (c->p >= c->end) return -1;
		if (*c->p == '}') { c->p++; return 0; }
		if (*c->p != ',') return -1;
		c->p++;
	}
}

static int jskip_value(struct jcur *c)
{
	jskip(c);
	if (c->p >= c->end) return -1;
	char ch = *c->p;
	if (ch == '"') {
		char *s = jparse_string(c);
		if (!s) return -1;
		free(s);
		return 0;
	}
	if (ch == '{') return jskip_object(c);
	if (ch == '[') return jskip_array(c);
	if (ch == 't' && c->end - c->p >= 4 && !memcmp(c->p, "true", 4)) { c->p += 4; return 0; }
	if (ch == 'f' && c->end - c->p >= 5 && !memcmp(c->p, "false", 5)) { c->p += 5; return 0; }
	if (ch == 'n' && c->end - c->p >= 4 && !memcmp(c->p, "null", 4)) { c->p += 4; return 0; }
	if (ch == '-' || isdigit((unsigned char)ch)) {
		if (ch == '-') c->p++;
		while (c->p < c->end && (isdigit((unsigned char)*c->p) || *c->p == '.' || *c->p == 'e'
					 || *c->p == 'E' || *c->p == '+' || *c->p == '-'))
			c->p++;
		return 0;
	}
	set_err(c->err, c->err_cap, "safetensors JSON: unexpected value");
	return -1;
}

static int parse_metadata(struct jcur *c, int *fully_logical)
{
	if (jexpect(c, '{')) return -1;
	jskip(c);
	if (c->p < c->end && *c->p == '}') { c->p++; return 0; }
	for (;;) {
		char *k = jparse_string(c);
		if (!k) return -1;
		if (jexpect(c, ':')) { free(k); return -1; }
		if (!strcmp(k, "fully_logical")) {
			char *v = jparse_string(c);
			if (!v) { free(k); return -1; }
			*fully_logical = !strcmp(v, "true");
			free(v);
		} else {
			if (jskip_value(c)) { free(k); return -1; }
		}
		free(k);
		jskip(c);
		if (c->p >= c->end) return -1;
		if (*c->p == '}') { c->p++; return 0; }
		if (*c->p != ',') return -1;
		c->p++;
	}
}

static int parse_tensor_entry(struct jcur *c, struct nr_st_tensor *t, uint64_t *stop_out)
{
	int got_dtype = 0, got_shape = 0, got_offsets = 0;
	uint64_t start = 0, stop = 0;
	if (jexpect(c, '{')) return -1;
	jskip(c);
	if (c->p < c->end && *c->p == '}') { c->p++; goto done; }
	for (;;) {
		char *k = jparse_string(c);
		if (!k) return -1;
		if (jexpect(c, ':')) { free(k); return -1; }
		if (!strcmp(k, "dtype")) {
			char *dt = jparse_string(c);
			if (!dt) { free(k); return -1; }
			if (!strcmp(dt, "F16")) t->dtype = NR_ST_F16;
			else if (!strcmp(dt, "F32")) t->dtype = NR_ST_F32;
			else {
				set_err(c->err, c->err_cap, "%s: unsupported dtype %s", t->name, dt);
				free(dt);
				free(k);
				return -1;
			}
			free(dt);
			got_dtype = 1;
		} else if (!strcmp(k, "shape")) {
			if (jexpect(c, '[')) { free(k); return -1; }
			jskip(c);
			t->ndim = 0;
			if (c->p < c->end && *c->p == ']') {
				c->p++;
			} else {
				for (;;) {
					uint64_t dim = 0;
					if (jparse_u64(c, &dim)) { free(k); return -1; }
					if (t->ndim >= NR_ST_MAX_DIMS) {
						set_err(c->err, c->err_cap, "%s: too many dimensions", t->name);
						free(k);
						return -1;
					}
					t->shape[t->ndim++] = dim;
					jskip(c);
					if (c->p >= c->end) { free(k); return -1; }
					if (*c->p == ']') { c->p++; break; }
					if (*c->p != ',') { free(k); return -1; }
					c->p++;
				}
			}
			got_shape = 1;
		} else if (!strcmp(k, "data_offsets")) {
			if (jexpect(c, '[') || jparse_u64(c, &start) || jexpect(c, ',')
			    || jparse_u64(c, &stop) || jexpect(c, ']')) {
				free(k);
				return -1;
			}
			got_offsets = 1;
		} else {
			if (jskip_value(c)) { free(k); return -1; }
		}
		free(k);
		jskip(c);
		if (c->p >= c->end) return -1;
		if (*c->p == '}') { c->p++; break; }
		if (*c->p != ',') return -1;
		c->p++;
	}
done:
	if (!got_dtype || !got_shape || !got_offsets) {
		set_err(c->err, c->err_cap, "%s: incomplete tensor header", t->name);
		return -1;
	}
	uint64_t nelem = 1;
	for (int i = 0; i < t->ndim; i++) {
		if (t->shape[i] && nelem > UINT64_MAX / t->shape[i]) {
			set_err(c->err, c->err_cap, "%s: shape overflow", t->name);
			return -1;
		}
		nelem *= t->shape[i];
	}
	uint64_t elem_size = t->dtype == NR_ST_F32 ? 4u : 2u;
	if (stop < start || stop - start != nelem * elem_size) {
		set_err(c->err, c->err_cap, "%s: data_offsets size mismatch", t->name);
		return -1;
	}
	t->nelem = nelem;
	t->offset = start;
	t->nbytes = stop - start;
	*stop_out = stop;
	return 0;
}

static uint64_t fnv1a(const char *s)
{
	uint64_t h = 14695981039346656037ull;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		h ^= *p;
		h *= 1099511628211ull;
	}
	return h;
}

static int build_index(struct nr_safetensors *st, char *err, size_t err_cap)
{
	size_t nb = 64;
	while (nb < st->count * 2 + 16) nb *= 2;
	size_t *b = (size_t *)malloc(nb * sizeof *b);
	if (!b) { set_err(err, err_cap, "out of memory"); return -1; }
	for (size_t i = 0; i < nb; i++) b[i] = SIZE_MAX;
	for (size_t i = 0; i < st->count; i++) {
		size_t slot = (size_t)(fnv1a(st->tensors[i].name) & (nb - 1));
		while (b[slot] != SIZE_MAX) {
			if (!strcmp(st->tensors[b[slot]].name, st->tensors[i].name)) {
				free(b);
				set_err(err, err_cap, "duplicate tensor %s", st->tensors[i].name);
				return -1;
			}
			slot = (slot + 1) & (nb - 1);
		}
		b[slot] = i;
	}
	st->bucket_count = nb;
	st->buckets = b;
	return 0;
}

static int map_file_ro(const char *path, struct nr_safetensors *st, char *err, size_t err_cap)
{
#ifdef _WIN32
	int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
	if (wlen <= 0) { set_err(err, err_cap, "invalid path"); return -1; }
	wchar_t *wpath = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
	if (!wpath) { set_err(err, err_cap, "out of memory"); return -1; }
	MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wlen);
	HANDLE hf = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL, NULL);
	free(wpath);
	if (hf == INVALID_HANDLE_VALUE) {
		set_err(err, err_cap, "cannot open %s (error %lu)", path, (unsigned long)GetLastError());
		return -1;
	}
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(hf, &sz) || sz.QuadPart < 8) {
		CloseHandle(hf);
		set_err(err, err_cap, "%s: too small", path);
		return -1;
	}
	HANDLE hm = CreateFileMappingW(hf, NULL, PAGE_READONLY, 0, 0, NULL);
	if (!hm) {
		CloseHandle(hf);
		set_err(err, err_cap, "CreateFileMappingW failed (%lu)", (unsigned long)GetLastError());
		return -1;
	}
	void *view = MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0);
	if (!view) {
		CloseHandle(hm);
		CloseHandle(hf);
		set_err(err, err_cap, "MapViewOfFile failed (%lu)", (unsigned long)GetLastError());
		return -1;
	}
	st->os_file = hf;
	st->os_map = hm;
	st->mapping = view;
	st->file_size = (size_t)sz.QuadPart;
	return 0;
#else
	int fd = open(path, O_RDONLY);
	if (fd < 0) { set_err(err, err_cap, "cannot open %s: %s", path, strerror(errno)); return -1; }
	struct stat sb;
	if (fstat(fd, &sb) < 0 || sb.st_size < 8) {
		close(fd);
		set_err(err, err_cap, "%s: stat failed or too small", path);
		return -1;
	}
	void *view = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (view == MAP_FAILED) {
		close(fd);
		set_err(err, err_cap, "mmap failed: %s", strerror(errno));
		return -1;
	}
	st->posix_fd = fd;
	st->mapping = view;
	st->file_size = (size_t)sb.st_size;
	return 0;
#endif
}

int nr_st_open(const char *path, struct nr_safetensors *out, char *err, size_t err_cap)
{
	if (!path || !out) { set_err(err, err_cap, "invalid arguments"); return -1; }
	memset(out, 0, sizeof *out);
	out->posix_fd = -1;
	if (map_file_ro(path, out, err, err_cap)) return -1;

	const uint8_t *blob = (const uint8_t *)out->mapping;
	uint64_t hlen = 0;
	for (int i = 0; i < 8; i++) hlen |= ((uint64_t)blob[i]) << (8 * i);
	if (hlen == 0 || hlen > (uint64_t)out->file_size - 8u || hlen > (64ull << 20)) {
		set_err(err, err_cap, "%s: bad safetensors header length", path);
		nr_st_close(out);
		return -1;
	}
	out->data_base = 8u + hlen;

	struct jcur cur = { (const char *)(blob + 8), (const char *)(blob + 8 + hlen), err, err_cap };
	if (jexpect(&cur, '{')) { nr_st_close(out); return -1; }
	jskip(&cur);
	size_t cap = 0;
	if (cur.p < cur.end && *cur.p == '}') {
		cur.p++;
	} else {
		for (;;) {
			char *name = jparse_string(&cur);
			if (!name) { nr_st_close(out); return -1; }
			if (jexpect(&cur, ':')) { free(name); nr_st_close(out); return -1; }
			if (!strcmp(name, "__metadata__")) {
				free(name);
				if (parse_metadata(&cur, &out->fully_logical)) { nr_st_close(out); return -1; }
			} else {
				if (out->count == cap) {
					size_t ncap = cap ? cap * 2 : 1024;
					struct nr_st_tensor *nt = (struct nr_st_tensor *)realloc(
						out->tensors, ncap * sizeof *nt);
					if (!nt) {
						free(name);
						set_err(err, err_cap, "out of memory");
						nr_st_close(out);
						return -1;
					}
					out->tensors = nt;
					cap = ncap;
				}
				struct nr_st_tensor *t = &out->tensors[out->count];
				memset(t, 0, sizeof *t);
				t->name = name;
				uint64_t stop = 0;
				if (parse_tensor_entry(&cur, t, &stop)) {
					free(t->name);
					nr_st_close(out);
					return -1;
				}
				if (stop > (uint64_t)out->file_size - out->data_base) {
					set_err(err, err_cap, "%s: tensor past end of file", t->name);
					free(t->name);
					nr_st_close(out);
					return -1;
				}
				t->data = blob + out->data_base + t->offset;
				out->count++;
			}
			jskip(&cur);
			if (cur.p >= cur.end) {
				set_err(err, err_cap, "safetensors JSON: unexpected EOF");
				nr_st_close(out);
				return -1;
			}
			if (*cur.p == '}') { cur.p++; break; }
			if (*cur.p != ',') {
				set_err(err, err_cap, "safetensors JSON: expected ',' or '}'");
				nr_st_close(out);
				return -1;
			}
			cur.p++;
		}
	}
	jskip(&cur);
	if (cur.p != cur.end) {
		set_err(err, err_cap, "safetensors JSON: trailing bytes");
		nr_st_close(out);
		return -1;
	}
	if (!out->fully_logical) {
		set_err(err, err_cap, "weights must declare fully_logical=true");
		nr_st_close(out);
		return -1;
	}
	if (build_index(out, err, err_cap)) {
		nr_st_close(out);
		return -1;
	}
	return 0;
}

void nr_st_close(struct nr_safetensors *st)
{
	if (!st) return;
	for (size_t i = 0; i < st->count; i++) free(st->tensors[i].name);
	free(st->tensors);
	free(st->buckets);
	if (st->mapping) {
#ifdef _WIN32
		UnmapViewOfFile(st->mapping);
		if (st->os_map) CloseHandle((HANDLE)st->os_map);
		if (st->os_file) CloseHandle((HANDLE)st->os_file);
#else
		munmap(st->mapping, st->file_size);
		if (st->posix_fd >= 0) close(st->posix_fd);
#endif
	}
	memset(st, 0, sizeof *st);
	st->posix_fd = -1;
}

const struct nr_st_tensor *nr_st_find(const struct nr_safetensors *st, const char *name)
{
	if (!st || !name || !st->buckets || !st->bucket_count) return NULL;
	size_t slot = (size_t)(fnv1a(name) & (st->bucket_count - 1));
	while (st->buckets[slot] != SIZE_MAX) {
		const struct nr_st_tensor *t = &st->tensors[st->buckets[slot]];
		if (!strcmp(t->name, name)) return t;
		slot = (slot + 1) & (st->bucket_count - 1);
	}
	return NULL;
}

int nr_st_read_f32(const struct nr_st_tensor *t, float *dst, size_t max_elems)
{
	if (!t || !dst || t->nelem > max_elems) return -1;
	if (t->dtype == NR_ST_F32) {
		memcpy(dst, t->data, (size_t)t->nbytes);
	} else {
		const uint16_t *src = (const uint16_t *)t->data;
		for (uint64_t i = 0; i < t->nelem; i++) dst[i] = nr_half_to_float(src[i]);
	}
	return 0;
}

int nr_st_read_f16(const struct nr_st_tensor *t, uint16_t *dst, size_t max_elems)
{
	if (!t || !dst || t->nelem > max_elems) return -1;
	if (t->dtype == NR_ST_F16) {
		memcpy(dst, t->data, (size_t)t->nbytes);
	} else {
		const float *src = (const float *)t->data;
		for (uint64_t i = 0; i < t->nelem; i++) dst[i] = nr_float_to_half(src[i]);
	}
	return 0;
}
