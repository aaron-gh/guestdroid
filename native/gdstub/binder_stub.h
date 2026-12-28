#ifndef GDSTUB_BINDER_STUB_H
#define GDSTUB_BINDER_STUB_H
#include <stdint.h>

#include <stddef.h>
#include <linux/android/binder.h>

/* A reply under construction. */
struct parcel {
	uint8_t data[65536];
	size_t len;
	binder_size_t offs[4];
	size_t noffs;
};

void put32(struct parcel *p, uint32_t v);
void put64(struct parcel *p, uint64_t v);
void put_string16(struct parcel *p, const char *s);

/* A binder service whose methods return "no exception" and the int32 VALUE (the result of
 * boolean and int methods; ignored by void methods), unless REPLY (if set) builds the reply of
 * transaction CODE (request data IN) itself and returns nonzero. */
struct stub_service {
	const char *name, *interface;
	int32_t value;
	int (*reply)(uint32_t code, const uint8_t *in, size_t inlen, struct parcel *out);
};

/* Puts a binder object of SVC (one of those binder_stub_serve answers; a NULL name is not
 * registered) into a reply. */
void put_service(struct parcel *p, const struct stub_service *svc);

/* Registers the services (those with a name) (one binder descriptor: a process opens the driver once) and answers
 * their transactions. Does not return unless binder fails. SVC must stay valid. */
int binder_stub_serve(const struct stub_service *svc, int nsvc);

/* The guest's API level (ro.build.version.sdk in /system/build.prop). */
int api_level(void);

/* The transaction a reply function is answering (its objects: the offsets array). */
extern const struct binder_transaction_data *binder_stub_txn;

/* An interface token (strict mode, work source, header and name, as the API level writes it). */
void put_token(struct parcel *p, const char *iface);

/* Takes a strong reference to HANDLE (a binder received in binder_stub_txn) so it stays valid. */
void binder_stub_acquire(uint32_t handle);

/* Sends a one-way transaction to HANDLE (from a reply function). */
void binder_stub_oneway(uint32_t handle, uint32_t code, const struct parcel *p);
#endif
