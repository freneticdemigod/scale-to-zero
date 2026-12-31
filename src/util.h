#ifndef ZEROD_UTIL_H
#define ZEROD_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define MS_NS ((uint64_t)1000000)
#define US_NS ((uint64_t)1000)

uint64_t now_ns(void);

/* One JSON line on stderr; fmt adds fields and must start with a comma. */
void event(const char *ev, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void die(const char *fmt, ...)
	__attribute__((format(printf, 1, 2), noreturn));

void *xrealloc(void *p, size_t n);

/* Both return 0, or -1 with errno set. */
int write_str(const char *path, const char *s);
int read_str(const char *path, char *buf, size_t cap);

#endif
