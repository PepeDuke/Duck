// NetChannel's native ring, shared by every platform's socket code.
#pragma once

// A UdpEndpoint as Duck lays it out: int family, byte[16] address, int port,
// uint scope id. Each platform's socket code checks its own struct matches.
constexpr int DuckChannelEndpointBytes = 28;

struct DuckChannel;

extern "C" {
DuckChannel *duck_channel_create(int slots, int slotBytes);
void duck_channel_retain(DuckChannel *channel);
void duck_channel_release(DuckChannel *channel);
// Producer side. 1 when stored; 0 when full, too large or refused.
int duck_channel_push(DuckChannel *channel, const char *data, int size, const void *sender, long long ticks);
// Reserves the producer side for a socket: Duck's Push is then refused, so
// there is only ever one producer. 0 if it is already reserved.
int duck_channel_claim(DuckChannel *channel);
void duck_channel_unclaim(DuckChannel *channel);
}

// UdpBatch's storage: datagrams queued for one send call, each copied into its
// own slot with its destination. Each platform's socket code sends them
// (duck_udp_send_batch) and calls duck_udp_batch_sent with how many left.
struct DuckUdpBatch {
    int slots = 0;
    int slotBytes = 0;
    int count = 0;           // queued datagrams, always from slot 0
    long long failed = 0;    // dropped by a send because of their destination
    char *storage = nullptr; // slots * slotBytes
    int *sizes = nullptr;
    unsigned char (*peers)[DuckChannelEndpointBytes] = nullptr;
};

extern "C" {
DuckUdpBatch *duck_udp_batch_create(int slots, int slotBytes);
void duck_udp_batch_release(DuckUdpBatch *batch);
// 1 when queued; 0 when full, too large, or the arguments are bad.
int duck_udp_batch_add(DuckUdpBatch *batch, const char *data, int size, const void *destination);
void duck_udp_batch_clear(DuckUdpBatch *batch);
int duck_udp_batch_count(DuckUdpBatch *batch);
int duck_udp_batch_capacity(DuckUdpBatch *batch);
long long duck_udp_batch_failed(DuckUdpBatch *batch);
}
// Removes the first `done` datagrams (sent or dropped), keeping the order of
// the rest.
void duck_udp_batch_consume(DuckUdpBatch *batch, int done);
