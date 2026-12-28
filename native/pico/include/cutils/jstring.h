/* The libcutils string conversions Pico's engine uses (the guest's libcutils provides them). */
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
size_t strlen16(const char16_t *);
size_t strlen8to16(const char *);
char16_t *strdup8to16(const char *, size_t *);
char *strndup16to8(const char16_t *, size_t);
size_t strnlen16to8(const char16_t *, size_t);
char *strncpy16to8(char *, const char16_t *, size_t);
#ifdef __cplusplus
}
#endif
