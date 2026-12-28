/*
 * libgdc.so: Android 10's SwiftShader, run in Android 8 guests, links against this instead of
 * libc++.so (GuestDroid renames the dependency). It depends on the guest's own libc++.so and adds
 * the one symbol that library does not export: the out-of-line std::string destructor of newer
 * libc++ versions.
 */
extern void _ZdlPv(void *p); /* operator delete(void*) */

/* std::__1::basic_string<char>::~basic_string(), libc++ ABI v1, little endian: the long form is
 * flagged by bit 0 of the first byte; its data pointer is the third word. */
__attribute__((visibility("default")))
void _ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED2Ev(void *s) {
	unsigned char *b = s;
	if (b[0] & 1) _ZdlPv(*(void **)(b + 16));
}
