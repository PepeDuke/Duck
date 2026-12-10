// A bounded ring of fixed-size datagram slots, for exactly one producer thread
// (usually a socket's receive worker) and one consumer thread (the game loop).
// Neither side ever waits for the other: a full ring drops the new datagram
// and counts it, and an empty ring returns nothing. Portable C++; the only
// platform code is in the sockets that feed it.
#include "Channel.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#ifdef _WIN32
#include <malloc.h>
#endif

namespace {
struct SlotHeader {
    int size;
    unsigned char sender[DuckChannelEndpointBytes];
    long long ticks;
};
} // namespace

struct DuckChannel {
    std::atomic<long> references{1};
    std::atomic<int> claimed{0};
    uint64_t slots = 0;
    int slotBytes = 0;
    size_t stride = 0;
    char *storage = nullptr;
    std::atomic<uint64_t> dropped{0}, oversized{0};
    // Written by the producer only, read by both. Own cache lines, so the two
    // threads do not keep stealing one line from each other.
    alignas(64) std::atomic<uint64_t> tail{0};
    // Written by the consumer only. The slot at head stays lent out while the
    // consumer holds it (see duck_channel_next), so head moves on release.
    alignas(64) std::atomic<uint64_t> head{0};
    bool holding = false; // consumer only
};

static SlotHeader *slotAt(DuckChannel *c, uint64_t index) {
    return reinterpret_cast<SlotHeader *>(c->storage + (index % c->slots) * c->stride);
}

// Allocated with the C library rather than new, so the library needs no C++
// runtime on any system (the struct is over-aligned, which new would hand to
// the aligned operator new).
static DuckChannel *allocateChannel() {
    const size_t size = (sizeof(DuckChannel) + alignof(DuckChannel) - 1) & ~(alignof(DuckChannel) - 1);
#ifdef _WIN32
    void *memory = _aligned_malloc(size, alignof(DuckChannel));
#else
    void *memory = aligned_alloc(alignof(DuckChannel), size);
#endif
    return memory ? new (memory) DuckChannel : nullptr;
}

static void freeChannel(DuckChannel *c) {
    c->~DuckChannel();
#ifdef _WIN32
    _aligned_free(c);
#else
    free(c);
#endif
}

extern "C" DuckChannel *duck_channel_create(int slots, int slotBytes) {
    if (slots < 1 || slots > (1 << 20) || slotBytes < 1 || slotBytes > 65536) return nullptr;
    const size_t stride = (sizeof(SlotHeader) + static_cast<size_t>(slotBytes) + 15) & ~static_cast<size_t>(15);
    if (stride * static_cast<size_t>(slots) > (static_cast<size_t>(1) << 30)) return nullptr; // 1 GiB at most
    auto *c = allocateChannel();
    if (!c) return nullptr;
    c->storage = static_cast<char *>(calloc(static_cast<size_t>(slots), stride));
    if (!c->storage) {
        freeChannel(c);
        return nullptr;
    }
    c->slots = static_cast<uint64_t>(slots);
    c->slotBytes = slotBytes;
    c->stride = stride;
    return c;
}

extern "C" void duck_channel_retain(DuckChannel *c) {
    if (c) c->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void duck_channel_release(DuckChannel *c) {
    if (!c || c->references.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    free(c->storage);
    freeChannel(c);
}

extern "C" int duck_channel_claim(DuckChannel *c) {
    int expected = 0;
    return c && c->claimed.compare_exchange_strong(expected, 1) ? 1 : 0;
}

extern "C" void duck_channel_unclaim(DuckChannel *c) {
    if (c) c->claimed.store(0);
}

static int push(DuckChannel *c, const char *data, int size, const void *sender, long long ticks) {
    if (size < 0 || (size > 0 && !data)) return 0;
    if (size > c->slotBytes) {
        c->oversized.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const uint64_t tail = c->tail.load(std::memory_order_relaxed);
    if (tail - c->head.load(std::memory_order_acquire) >= c->slots) {
        c->dropped.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    SlotHeader *slot = slotAt(c, tail);
    slot->size = size;
    slot->ticks = ticks;
    if (sender) memcpy(slot->sender, sender, DuckChannelEndpointBytes);
    else memset(slot->sender, 0, DuckChannelEndpointBytes);
    if (size) memcpy(slot + 1, data, static_cast<size_t>(size));
    c->tail.store(tail + 1, std::memory_order_release); // publishes the slot
    return 1;
}

// For sockets: ignores the claim, since the socket is the claimed producer.
extern "C" int duck_channel_push(DuckChannel *c, const char *data, int size, const void *sender, long long ticks) {
    return c ? push(c, data, size, sender, ticks) : 0;
}

// For Duck's NetChannel.Push: refused while a socket feeds the channel.
extern "C" int duck_channel_push_owned(DuckChannel *c, const char *data, int size, const void *sender,
                                       long long ticks) {
    if (!c || c->claimed.load(std::memory_order_acquire)) return 0;
    return push(c, data, size, sender, ticks);
}

// Gives the next datagram's bytes, or null when there is none. The slot
// handed out by the previous call is returned to the producer first, so the
// bytes stay valid until the next call; draining until null returns them all.
extern "C" const char *duck_channel_next(DuckChannel *c, int *size, void *sender, long long *ticks) {
    if (!c) return nullptr;
    uint64_t head = c->head.load(std::memory_order_relaxed);
    if (c->holding) {
        c->holding = false;
        c->head.store(++head, std::memory_order_release); // the producer may reuse it now
    }
    if (head == c->tail.load(std::memory_order_acquire)) return nullptr;
    const SlotHeader *slot = slotAt(c, head);
    c->holding = true;
    if (size) *size = slot->size;
    if (ticks) *ticks = slot->ticks;
    if (sender) memcpy(sender, slot->sender, DuckChannelEndpointBytes);
    return reinterpret_cast<const char *>(slot + 1);
}

// Datagrams waiting, not counting one the consumer still holds. Exact on the
// consumer's thread; a moment's snapshot elsewhere.
extern "C" int duck_channel_count(DuckChannel *c) {
    if (!c) return 0;
    const uint64_t waiting = c->tail.load(std::memory_order_acquire) - c->head.load(std::memory_order_acquire);
    return static_cast<int>(waiting - (c->holding && waiting ? 1 : 0));
}

extern "C" int duck_channel_capacity(DuckChannel *c) { return c ? static_cast<int>(c->slots) : 0; }

extern "C" long long duck_channel_dropped(DuckChannel *c) {
    return c ? static_cast<long long>(c->dropped.load(std::memory_order_relaxed)) : 0;
}

extern "C" long long duck_channel_oversized(DuckChannel *c) {
    return c ? static_cast<long long>(c->oversized.load(std::memory_order_relaxed)) : 0;
}

// ---- UdpBatch: datagrams queued for one send call ----

extern "C" DuckUdpBatch *duck_udp_batch_create(int slots, int slotBytes) {
    if (slots < 1 || slots > 65536 || slotBytes < 1 || slotBytes > 65527) return nullptr;
    if (static_cast<uint64_t>(slots) * static_cast<uint64_t>(slotBytes) > (uint64_t(1) << 30)) return nullptr;
    void *memory = malloc(sizeof(DuckUdpBatch)); // no C++ runtime in the Net library
    if (!memory) return nullptr;
    DuckUdpBatch *b = new (memory) DuckUdpBatch;
    b->slots = slots;
    b->slotBytes = slotBytes;
    b->storage = static_cast<char *>(malloc(static_cast<size_t>(slots) * static_cast<size_t>(slotBytes)));
    b->sizes = static_cast<int *>(malloc(sizeof(int) * static_cast<size_t>(slots)));
    b->peers = static_cast<unsigned char (*)[DuckChannelEndpointBytes]>(malloc(static_cast<size_t>(DuckChannelEndpointBytes) * static_cast<size_t>(slots)));
    if (!b->storage || !b->sizes || !b->peers) {
        duck_udp_batch_release(b);
        return nullptr;
    }
    return b;
}

extern "C" void duck_udp_batch_release(DuckUdpBatch *b) {
    if (!b) return;
    free(b->storage);
    free(b->sizes);
    free(b->peers);
    b->~DuckUdpBatch();
    free(b);
}

extern "C" int duck_udp_batch_add(DuckUdpBatch *b, const char *data, int size, const void *destination) {
    if (!b || !destination || size < 0 || (size > 0 && !data)) return 0;
    if (size > b->slotBytes || b->count >= b->slots) return 0;
    const int i = b->count++;
    if (size) memcpy(b->storage + static_cast<size_t>(i) * static_cast<size_t>(b->slotBytes), data, static_cast<size_t>(size));
    b->sizes[i] = size;
    memcpy(b->peers[i], destination, DuckChannelEndpointBytes);
    return 1;
}

extern "C" void duck_udp_batch_clear(DuckUdpBatch *b) {
    if (b) b->count = 0;
}

extern "C" int duck_udp_batch_count(DuckUdpBatch *b) { return b ? b->count : 0; }
extern "C" int duck_udp_batch_capacity(DuckUdpBatch *b) { return b ? b->slots : 0; }
extern "C" long long duck_udp_batch_failed(DuckUdpBatch *b) { return b ? b->failed : 0; }

void duck_udp_batch_consume(DuckUdpBatch *b, int done) {
    if (!b || done <= 0) return;
    if (done >= b->count) {
        b->count = 0;
        return;
    }
    // Only after a full send buffer, so the copy is rare.
    const int rest = b->count - done;
    const size_t stride = static_cast<size_t>(b->slotBytes);
    for (int i = 0; i < rest; i++) {
        const int from = done + i;
        memcpy(b->storage + i * stride, b->storage + from * stride, static_cast<size_t>(b->sizes[from]));
        b->sizes[i] = b->sizes[from];
        memcpy(b->peers[i], b->peers[from], DuckChannelEndpointBytes);
    }
    b->count = rest;
}
