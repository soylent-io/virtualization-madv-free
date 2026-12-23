// Request from the host app to vzunmap: free these guest pages, which the guest reported as
// free (VIRTIO_BALLOON_F_REPORTING). The app writes it to a page of the reported memory and
// posts VZUNMAP_NOTIFY with the page number and the low half of the nonce as its state.
#pragma once
#include <stdatomic.h>
#include <stdint.h>

#define VZUNMAP_NOTIFY "io.soylent.vzunmap.free"
#define VZUNMAP_MAGIC 0x56555a4d61696c31ull
#define VZUNMAP_MAXN 128

enum { VZ_REQUEST = 1, VZ_BUSY, VZ_DONE, VZ_FAILED, VZ_CANCELLED };

typedef struct {
    uint64_t magic, nonce;
    _Atomic uint32_t state; // app: REQUEST, or REQUEST -> CANCELLED; library: REQUEST -> BUSY -> DONE or FAILED
    uint32_t n;
    struct { uint64_t gpa, len; } r[VZUNMAP_MAXN];
} vzunmap_mailbox_t; // the page holding it is not freed

static inline uint64_t vzunmap_state(uint64_t gpa, uint64_t nonce) { return (nonce << 32) | (gpa >> 12); }
