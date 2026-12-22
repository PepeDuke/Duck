"""Exercise the built-in Net interface across separately compiled Duck modules."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from queue import Queue
from threading import Thread

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", required=True)
parser.add_argument("--clang", required=True)
args = parser.parse_args()

# Manual-reset events for the callback tests, in plain Duck so they run on
# every system: a callback raises a flag, the main thread polls it with a
# timeout in milliseconds. WaitForSingleObject gives 0 when raised, 258 on
# timeout, the same as the Win32 call the tests were first written against.
EVENTS = """    int [16] Raised
    int Made
    void* CreateEventW(void* security, int manual, int initial, void* eventName)
    {
        Made++
        return (void*)(long)Made
    }
    int SetEvent(void* event)
    {
        ${
            Raised[(int)(long)event] = 1
        }
        return 1
    }
    int WaitForSingleObject(void* event, int timeout)
    {
        for i : 0...timeout
        {
            int raised = 0
            ${
                raised = Raised[(int)(long)event]
            }
            if raised == 1
                return 0
            Sleep(0.001)
        }
        return 258
    }
    int CloseHandle(void* event)
    {
        return 1
    }
"""
if os.name == "nt":
    THREAD_ID = """    extern "C" uint GetCurrentThreadId()
    uint CurrentThread()
    {
        return GetCurrentThreadId()
    }
"""
else:
    THREAD_ID = """    extern "C" int gettid()
    uint CurrentThread()
    {
        return (uint)gettid()
    }
"""

with tempfile.TemporaryDirectory(prefix="duck net ") as directory:
    def run(*command, success=True):
        result = subprocess.run(command, cwd=directory, capture_output=True, text=True, timeout=30)
        if success and result.returncode:
            raise RuntimeError(result.stdout + result.stderr)
        return result

    root = Path(directory)
    (root / "host.dk").write_text("""
TcpListener* Host()
{
    server : Net.ListenTcp("127.0.0.1", 0)
    return ::server
}
""")
    (root / "app.dk").write_text("""
int ReleasedPort()
{
    local : Net.ListenTcp("127.0.0.1", 0)
    if !local { return -1 }
    return local.Port()
}
Main()
{
    listener : Host()
    if !listener { return }
    missing : listener.Accept()
    Print(!missing && listener.AcceptStatus == 0)
    port : listener.Port()
    client : Net.ConnectTcp("localhost", port)
    if !client { return }
    while client.Status() == 0 { }
    Print(client.Status() == 1)
    while true {
        peer : listener.Accept()
        if listener.AcceptStatus < 0 { return }
        if !peer { continue }
        listener.Close()
        byte [] message = {0, 255, 42}
        byte [] buffer = {11, 22, 33}
        Print(peer.Read(buffer) == -2)
        int sent = 0
        while sent < message.Len {
            n : client.WriteAt(message, sent)
            if n == -1 { return }
            if n > 0 { sent += n }
        }
        int received = 0
        while received < buffer.Len {
            n : peer.ReadAt(buffer, received)
            if n == -1 || n == 0 { return }
            if n > 0 { received += n }
        }
        Print(buffer[0] == 0 && buffer[1] == 255 && buffer[2] == 42)
        peer.Close()
        peer.Close()
        Print(peer.Read(buffer) == -1)
        int eof = -2
        while eof == -2 { eof = client.Read(buffer) }
        Print(eof == 0)
        break
    }
    refused : Net.ConnectTcp("127.0.0.1", port)
    if !refused { return }
    while refused.Status() == 0 { }
    Print(refused.Status() == -1)
    bad : Net.ConnectTcp("localhost", 65536)
    Print(!bad)
    localPort : ReleasedPort()
    reopened : Net.ListenTcp("127.0.0.1", localPort)
    Print(reopened != null)
    pending : Net.ConnectTcp("localhost", port)
    if !pending { return }
    pending.Close()
    Print(pending.Status() == -1)
}
""")
    run(args.compiler, "--library", "--interface", "host.dki", "host.dk", "-o", "host.ll")
    run(args.compiler, "--import", "host.dki", "app.dk", "-o", "app.ll")
    run(args.clang, "host.ll", "app.ll", "-o", "net.exe")
    result = run(str(root / "net.exe"))
    assert result.stdout.splitlines() == ["1"] * 10, result.stdout

    (root / "invalid.dk").write_text("""
Main() {
    listener : Net.ListenTcp("127.0.0.1", 0)
    byte [] buffer = {1}
    listener.Write(buffer)
}
""")
    result = run(args.compiler, "invalid.dk", "-o", "invalid.ll", success=False)
    assert result.returncode and "Write" in result.stderr, result.stderr

    (root / "udp_host.dk").write_text("""
UdpSocket* Bind(string ip)
{
    socket : Net.BindUdp(ip, 0)
    return ::socket
}
""")
    (root / "udp.dk").write_text("""
Exchange(string ip, int family)
{
    receiver : Bind(ip)
    sender : Bind(ip)
    if !receiver || !sender { return }
    UdpEndpoint dest = Net.UdpAddress(ip, receiver.Port())
    UdpEndpoint source()
    byte [] data = {0, 255, 42}
    byte [] buffer = {4, 5, 6}
    byte [] empty
    Print(receiver.ReceiveFrom(buffer, source) == -2)
    Print(sender.SendTo(data, dest) == 3)
    Print(sender.SendTo(empty, dest) == 0)
    int n = -2
    while n == -2 { n = receiver.ReceiveFrom(buffer, source) }
    Print(n == 3 && buffer[0] == 0 && buffer[1] == 255 && buffer[2] == 42)
    Print(source.Family == family && source.Port == sender.Port())
    Print(receiver.SendTo(buffer, source) == 3)
    n = -2
    while n == -2 { n = sender.ReceiveFrom(data, source) }
    Print(n == 3 && source.Port == receiver.Port())
    n = -2
    while n == -2 { n = receiver.ReceiveFrom(empty, source) }
    Print(n == 0)
    Print(sender.SendTo(data, dest) == 3)
    byte [] small = {17}
    n = -2
    while n == -2 { n = receiver.ReceiveFrom(small, source) }
    Print(n == -3 && small[0] == 17)
    Print(receiver.ReceiveFrom(small, source) == -2)
    byte [] large
    for i : 0; i < 8192; i++ { large += (byte)(i % 251) }
    Print(sender.SendTo(large, dest) == 8192)
    large[8191] = 0
    n = -2
    while n == -2 { n = receiver.ReceiveFrom(large, source) }
    Print(n == 8192 && large[8191] == (byte)(8191 % 251))
    while large.Len <= 65527 { large += (byte)0 }
    Print(sender.SendTo(large, dest) == -3 && receiver.ReceiveFrom(buffer, source) == -2)
    receiver.Close()
    receiver.Close()
    Print(receiver.Port() == -1 && receiver.ReceiveFrom(buffer, source) == -1)
}
Main()
{
    Exchange("127.0.0.1", 4)
    Exchange("::1", 6)
    UdpEndpoint invalid = Net.UdpAddress("invalid", 123)
    Print(invalid.Family == 0)
    UdpEndpoint scoped = Net.UdpAddress("fe80::1%13", 321)
    Print(scoped.Family == 6 && scoped.ScopeId == 13 && scoped.Port == 321)
    // Names: a local one, a number, one that can't exist, none at all, and one dropped early.
    local : Net.LookupUdp("localhost")
    while local.Status() == 0 { }
    bool loopback = false
    int found = 0
    UdpEndpoint at = local.Address(0, 77)
    while at.Family != 0
    {
        if at.Family == 4 && at.Address[0] == 127 && at.Address[3] == 1 && at.Port == 77 { loopback = true }
        found++
        at = local.Address(found, 77)
    }
    Print(local.Status() == 1 && loopback)
    number : Net.LookupUdp("127.0.0.1")
    while number.Status() == 0 { }
    at = number.Address(0, 9)
    Print(at.Family == 4 && at.Address[0] == 127 && at.Port == 9)
    missing : Net.LookupUdp("no-such-host.invalid")
    while missing.Status() == 0 { }
    at = missing.Address(0, 9)
    Print(missing.Status() == -1 && at.Family == 0)
    none : Net.LookupUdp("")
    Print(none == null)
    early : Net.LookupUdp("no-such-host.invalid")
    early = null
    Print(early == null)
}
""")
    run(args.compiler, "--library", "--interface", "udp.dki", "udp_host.dk", "-o", "udp_host.ll")
    run(args.compiler, "--import", "udp.dki", "udp.dk", "-o", "udp.ll")
    run(args.clang, "udp_host.ll", "udp.ll", "-o", "udp.exe")
    result = run(str(root / "udp.exe"))
    assert result.stdout.splitlines() == ["1"] * 37, result.stdout
    (root / "events.dk").write_text("""
Signals
#{{
{EVENTS}{THREAD_ID}    void* Connected
    void* Received
    void* Datagram
    void* Large
    void* Failed
    int Bytes
    uint Owner
}}
Accepted(NetIncoming& incoming)
{{
    client :: incoming.Connection
    byte [] bytes = {{1, 2, 3, 4}}
    client.Write(bytes)
}}
Connected(int status)
{{
    if status == 1 && Signals.CurrentThread() != Signals.Owner {{
        Signals.SetEvent(Signals.Connected)
    }}
}}
Received(NetReceiveEvent& event)
{{
    if event.Status == 2 && event.Data.Len == 2 {{ Signals.Bytes += event.Data[0] + event.Data[1] }}
    if event.Status == 0 && Signals.Bytes == 10 {{ Signals.SetEvent(Signals.Received) }}
}}
UdpSocket* MakeReceiver(int expectedPort)
{{
    receiver : Net.BindUdp("127.0.0.1", 0)
    int marker = 77
    receiver.OnReceive(@ (NetReceiveEvent& packet) {{
        if packet.Status == 2049 && packet.Data[512] == marker && packet.Data[2048] == marker && packet.Sender.Port == expectedPort {{
            Signals.SetEvent(Signals.Large)
        }}
    }})
    return ::receiver
}}
Main()
{{
    Signals.Owner = Signals.CurrentThread()
    Signals.Connected = Signals.CreateEventW(null, 1, 0, null)
    Signals.Received = Signals.CreateEventW(null, 1, 0, null)
    Signals.Datagram = Signals.CreateEventW(null, 1, 0, null)
    Signals.Large = Signals.CreateEventW(null, 1, 0, null)
    Signals.Failed = Signals.CreateEventW(null, 1, 0, null)
    config : Net.ReceiveSettings()
    config.TcpChunkBytes = 2
    config.SleepMs = 1
    Print(Net.SetReceiveSettings(config))
    config.SleepMs = 0
    Print(!Net.SetReceiveSettings(config))
    listener : Net.ListenTcp("127.0.0.1", 0)
    Print(listener.OnConnect(Accepted))
    client : Net.ConnectTcp("127.0.0.1", listener.Port())
    Print(client.OnConnect(Connected))
    Print(client.OnReceive(Received))
    Print(Signals.WaitForSingleObject(Signals.Connected, 5000) == 0)
    Print(Signals.WaitForSingleObject(Signals.Received, 5000) == 0)
    port : listener.Port()
    listener.Close()
    refused : Net.ConnectTcp("127.0.0.1", port)
    Print(refused.OnConnect(@ (int status) {{
        if status == -1 {{ Signals.SetEvent(Signals.Failed) }}
    }}))
    Print(Signals.WaitForSingleObject(Signals.Failed, 5000) == 0)
    refused.Close()
    client.Close()
    socket : Net.BindUdp("127.0.0.1", 0)
    sender : Net.BindUdp("127.0.0.1", 0)
    receiver : MakeReceiver(sender.Port())
    UdpEndpoint target = Net.UdpAddress("127.0.0.1", receiver.Port())
    byte [] large
    for i : 0; i < 2049; i++ {{ large += (byte)77 }}
    Print(sender.SendTo(large, target) == 2049)
    Print(Signals.WaitForSingleObject(Signals.Large, 5000) == 0)
    Print(receiver.ReceiveFrom(large, target) == -1)
    receiver.Close()
    int expected = sender.Port()
    Print(socket.OnReceive(@ (NetReceiveEvent& packet) {{
        if packet.Sender.Port == expected && packet.Status == 0 && packet.Data.Len == 0 {{
            socket.Close()
            Signals.SetEvent(Signals.Datagram)
        }}
    }}))
    Print(!socket.OnReceive(Received))
    byte [] empty
    UdpEndpoint dest = Net.UdpAddress("127.0.0.1", socket.Port())
    Print(sender.SendTo(empty, dest) == 0)
    Print(Signals.WaitForSingleObject(Signals.Datagram, 5000) == 0)
    socket.Close()
    Print(socket.Port() == -1 && !socket.OnReceive(Received))
    config.SleepMs = 60000
    Print(Net.SetReceiveSettings(config))
    idle : Net.BindUdp("127.0.0.1", 0)
    Print(idle.OnReceive(Received))
    idle.Close()
    Signals.CloseHandle(Signals.Large)
    Signals.CloseHandle(Signals.Failed)
    Signals.CloseHandle(Signals.Datagram)
    Signals.CloseHandle(Signals.Received)
    Signals.CloseHandle(Signals.Connected)
}}
""".format(EVENTS=EVENTS, THREAD_ID=THREAD_ID))
    run(args.compiler, "events.dk", "-o", "events.ll")
    run(args.clang, "events.ll", "-o", "events.exe")
    result = run(str(root / "events.exe"))
    assert result.stdout.splitlines() == ["1"] * 19, result.stdout

    # Game traffic: event-driven receive, ICMP resets, raw buffers, timestamps.
    (root / "game.dk").write_text("""
Signals
#{{
{EVENTS}    void* Packet
    void* Survived
    int Expected
    long Before
    long After
    byte [4] Copied
}}
Main()
{{
    Signals.Packet = Signals.CreateEventW(null, 1, 0, null)
    Signals.Survived = Signals.CreateEventW(null, 1, 0, null)
    Print(Net.ClockFrequency() > 0)
    long first = Net.Ticks()
    Print(Net.Ticks() >= first)

    // A retry interval far longer than the waits below: data must wake the
    // worker by itself.
    config : Net.ReceiveSettings()
    config.SleepMs = 60000
    Print(Net.SetReceiveSettings(config))

    receiver : Net.BindUdp("127.0.0.1", 0)
    sender : Net.BindUdp("127.0.0.1", 0)
    if !receiver || !sender {{ return }}
    Print(receiver.SetBufferSizes(1 << 20, 1 << 20))
    Print(!receiver.SetBufferSizes(-1, 0))
    Signals.Expected = sender.Port()
    Print(receiver.OnPacket(@ (NetPacket& packet) {{
        if packet.Size == 4 && packet.Sender.Port == Signals.Expected {{
            packet.CopyTo(0, &Signals.Copied[0], 4)
            Signals.After = packet.Ticks
            Signals.SetEvent(Signals.Packet)
        }}
    }}))
    Print(!receiver.OnReceive(@ (NetReceiveEvent& event) {{ }}))
    UdpEndpoint target = Net.UdpAddress("127.0.0.1", receiver.Port())
    byte [4] raw = {{9, 8, 7, 6}}
    // Let the worker reach its wait before sending.
    Signals.WaitForSingleObject(Signals.Survived, 200)
    Signals.Before = Net.Ticks()
    Print(sender.SendRaw(&raw[0], 4, target) == 4)
    Print(Signals.WaitForSingleObject(Signals.Packet, 5000) == 0)
    Print(Signals.Copied[0] == 9 && Signals.Copied[3] == 6)
    Print(Signals.After >= Signals.Before)
    byte [4] none
    Print(sender.SendRaw(&none[0], -1, target) == -1)

    // Sending to a closed port makes Windows queue a "port unreachable"
    // report. The socket must keep receiving from everyone else.
    dead : Net.BindUdp("127.0.0.1", 0)
    UdpEndpoint gone = Net.UdpAddress("127.0.0.1", dead.Port())
    dead.Close()
    for i : 0; i < 3; i++ {{ sender.SendRaw(&raw[0], 4, gone) }}
    Signals.WaitForSingleObject(Signals.Survived, 100)
    UdpEndpoint back = Net.UdpAddress("127.0.0.1", sender.Port())
    other : Net.BindUdp("127.0.0.1", 0)
    Print(other.SendRaw(&raw[0], 2, back) == 2)
    byte [16] into
    UdpEndpoint from()
    long when = 0
    int n = -2
    int spins = 0
    while n == -2 && spins < 5000000 {{
        n = sender.ReceiveRaw(&into[0], 16, from, when)
        spins++
    }}
    Print(n == 2 && into[0] == 9 && from.Port == other.Port() && when > 0)

    // The same through a callback: a reset report must not end delivery.
    for i : 0; i < 3; i++ {{ sender.SendRaw(&raw[0], 4, gone) }}
    Print(sender.OnReceive(@ (NetReceiveEvent& event) {{
        if event.Status == 3 && event.Ticks > 0 {{ Signals.SetEvent(Signals.Survived) }}
    }}))
    Signals.WaitForSingleObject(Signals.Packet, 100)
    Print(other.SendRaw(&raw[0], 3, back) == 3)
    Print(Signals.WaitForSingleObject(Signals.Survived, 5000) == 0)

    receiver.Close()
    sender.Close()
    other.Close()
    Signals.CloseHandle(Signals.Packet)
    Signals.CloseHandle(Signals.Survived)
}}
""".format(EVENTS=EVENTS, THREAD_ID=THREAD_ID))
    run(args.compiler, "game.dk", "-o", "game.ll")
    run(args.clang, "game.ll", "-o", "game.exe")
    result = run(str(root / "game.exe"))
    assert result.stdout.splitlines() == ["1"] * 17, result.stdout

    # NetChannel. First the ring alone, under real threads: one producer and
    # one consumer, millions of datagrams, every byte checked in order.
    channel_source = Path(__file__).resolve().parents[1] / "Standard" / "Net"
    (root / "ring.cpp").write_text(r"""
#include "Channel.h"
#include <cstdio>
#include <cstring>
#include <thread>
extern "C" const char *duck_channel_next(DuckChannel *, int *, void *, long long *);
extern "C" long long duck_channel_dropped(DuckChannel *);
int main() {
    const unsigned total = 5000000;
    DuckChannel *c = duck_channel_create(256, 64);
    if (!c) return 1;
    std::thread producer([&] {
        unsigned char sender[DuckChannelEndpointBytes] = {};
        char data[64];
        for (unsigned i = 0; i < total;) {
            int size = 4 + (int)(i % 60);
            for (int b = 0; b < size; ++b) data[b] = (char)(i * 31 + b);
            memcpy(data, &i, 4);
            memcpy(sender, &i, 4);
            if (duck_channel_push(c, data, size, sender, (long long)i)) ++i;
        }
    });
    unsigned expected = 0, bad = 0;
    while (expected < total) {
        int size; long long ticks; unsigned char sender[DuckChannelEndpointBytes];
        const char *data = duck_channel_next(c, &size, sender, &ticks);
        if (!data) continue;
        unsigned value; memcpy(&value, data, 4);
        unsigned from; memcpy(&from, sender, 4);
        bool ok = value == expected && from == expected && ticks == (long long)expected && size == 4 + (int)(expected % 60);
        for (int b = 4; ok && b < size; ++b) ok = data[b] == (char)(expected * 31 + b);
        bad += !ok;
        ++expected;
    }
    producer.join();
    printf("%u %u %lld\n", expected, bad, duck_channel_dropped(c));
    duck_channel_release(c);
    return bad != 0;
}
""")
    run(args.clang, "-O2", "-std=c++17", "-I", channel_source, "ring.cpp", channel_source / "Channel.cpp", *([] if os.name == "nt" else ["-lstdc++", "-pthread"]), "-o", "ring.exe")
    result = run(str(root / "ring.exe"))
    # Every datagram arrives once, in order, intact. The producer retries when
    # the ring is full, so each refusal is counted as a drop.
    count, bad, _ = result.stdout.split()
    assert (count, bad) == ("5000000", "0"), result.stdout

    # Then from Duck: the ring's rules, a socket feeding it, and lifetimes.
    (root / "channel.dk").write_text("""

int First(NetPacket& packet)
{
    byte [1] first
    packet.CopyTo(0, &first[0], 1)
    return (int)first[0]
}

int Sequence(NetPacket& packet)
{
    byte [4] bytes
    packet.CopyTo(0, &bytes[0], 4)
    return (int)bytes[0] + (int)bytes[1] * 256 + (int)bytes[2] * 65536
}

Main()
{
    UdpEndpoint nobody
    byte [8] data
    NetPacket packet

    // The ring alone: order, a full ring, a datagram too large, emptiness.
    NetChannel ring(4, 8)
    Print(ring.IsReady())
    Print(!ring.Next(packet))
    for i : 0; i < 5; i++
    {
        data[0] = (byte)i
        ring.Push(&data[0], 1 + i % 3, nobody, (long)i)
    }
    Print(ring.Count() == 4)
    Print(ring.Dropped() == (long)1)
    Print(!ring.Push(&data[0], 9, nobody, (long)0))
    Print(ring.Oversized() == (long)1)
    int order = 0
    while ring.Next(packet)
    {
        if First(packet) == order && packet.Size == 1 + order % 3 && packet.Ticks == (long)order
            order++
    }
    Print(order == 4)
    Print(ring.Count() == 0)
    NetChannel wrong(0, 8)
    Print(!wrong.IsReady())
    Print(!wrong.Next(packet))

    // A socket delivering into a channel on its own worker thread.
    receiver : Net.BindUdp("127.0.0.1", 0)
    sender : Net.BindUdp("127.0.0.1", 0)
    receiver.SetBufferSizes(4194304, 0)
    to : Net.UdpAddress("127.0.0.1", receiver.Port())
    NetChannel inbox(4096, 64)
    Print(receiver.DeliverTo(inbox))
    Print(!receiver.DeliverTo(inbox))
    Print(!receiver.OnPacket(@ (NetPacket& p) { }))
    Print(!inbox.Push(&data[0], 1, nobody, (long)0))
    other : Net.BindUdp("127.0.0.1", 0)
    Print(!other.DeliverTo(inbox))

    long before = Net.Ticks()
    int sent = 0
    int received = 0
    int outOfOrder = 0
    long lastTicks = before
    int lateTicks = 0
    int fromSender = 0
    for batch : 0; batch < 20; batch++
    {
        for i : 0; i < 100; i++
        {
            data[0] = (byte)(sent % 256)
            data[1] = (byte)((sent / 256) % 256)
            data[2] = (byte)(sent / 65536)
            sender.SendRaw(&data[0], 8, to)
            sent++
        }
        int waited = 0
        while received < sent && waited < 2000
        {
            if inbox.Next(packet)
            {
                if Sequence(packet) != received
                    outOfOrder++
                if packet.Ticks < lastTicks
                    lateTicks++
                lastTicks = packet.Ticks
                if packet.Sender.Port == sender.Port()
                    fromSender++
                received++
            }
            else
            {
                Sleep(0.001)
                waited++
            }
        }
    }
    Print(received == sent)
    Print(outOfOrder == 0)
    Print(lateTicks == 0)
    Print(fromSender == sent)
    Print(inbox.Dropped() == (long)0)

    // The channel may go before its socket: the worker keeps the ring alive.
    {
        NetChannel brief(8, 64)
        Print(other.DeliverTo(brief))
    }
    otherAddress : Net.UdpAddress("127.0.0.1", other.Port())
    for i : 0; i < 50; i++
        sender.SendRaw(&data[0], 8, otherAddress)
    Sleep(0.05)
    other.Close()
    receiver.Close()
    sender.Close()

    // After its socket closes, the channel takes Duck's own pushes again.
    Print(inbox.Push(&data[0], 1, nobody, (long)0))
}
""")
    run(args.compiler, "channel.dk", "-o", "channel.ll")
    run(args.clang, "channel.ll", "-o", "channel.exe")
    result = run(str(root / "channel.exe"))
    assert result.stdout.splitlines() == ["1"] * 22, result.stdout
    print("NetChannel: 5000000 datagrams across threads in order; socket delivery checked")

    # UdpBatch. First its storage alone: what a partial send (a full send
    # buffer) leaves queued must keep its order and contents.
    (root / "batch.cpp").write_text(r"""
#include "Channel.h"
#include <cstdio>
#include <cstring>
int main() {
    DuckUdpBatch *b = duck_udp_batch_create(4, 8);
    unsigned char peer[DuckChannelEndpointBytes] = {};
    char data[9] = {};
    int ok = b != nullptr && !duck_udp_batch_create(0, 8) && !duck_udp_batch_create(4, 65528);
    for (int i = 0; i < 4; i++) {
        data[0] = (char)i;
        peer[0] = (unsigned char)(10 + i);
        ok &= duck_udp_batch_add(b, data, 1 + i, peer);
    }
    ok &= !duck_udp_batch_add(b, data, 1, peer);      // full
    duck_udp_batch_consume(b, 2);                       // two went out
    ok &= duck_udp_batch_count(b) == 2;
    for (int i = 0; i < 2; i++)
        ok &= b->storage[i * 8] == (char)(2 + i) && b->sizes[i] == 3 + i && b->peers[i][0] == 12 + i;
    ok &= !duck_udp_batch_add(b, data, 9, peer);      // larger than a slot
    ok &= duck_udp_batch_add(b, nullptr, 0, peer);     // an empty datagram
    ok &= !duck_udp_batch_add(b, nullptr, 1, peer) && !duck_udp_batch_add(b, data, -1, peer);
    duck_udp_batch_consume(b, 5);
    ok &= duck_udp_batch_count(b) == 0;
    duck_udp_batch_release(b);
    printf("%d\n", ok);
    return !ok;
}
""")
    run(args.clang, "-std=c++17", "-I", channel_source, "batch.cpp", channel_source / "Channel.cpp", *([] if os.name == "nt" else ["-lstdc++"]), "-o", "batch.exe")
    assert run(str(root / "batch.exe")).stdout.split() == ["1"]

    # Then through a socket: one SendBatch call, every datagram arriving in
    # order, a bad destination dropped without stopping the rest.
    (root / "batch.dk").write_text("""
Main()
{
    receiver : Net.BindUdp("127.0.0.1", 0)
    sender : Net.BindUdp("127.0.0.1", 0)
    if !receiver || !sender { return }
    UdpEndpoint target = Net.UdpAddress("127.0.0.1", receiver.Port())
    UdpEndpoint nowhere

    UdpBatch batch(8, 16)
    Print(batch.IsReady())
    Print(batch.Capacity() == 8)
    byte [16] out
    for i : 0; i < 6; i++
    {
        out[0] = (byte)(i + 1)
        out[1] = (byte)(100 + i)
        Print(batch.AddRaw(&out[0], 2 + i, target))
        out[0] = 0                     // Add copied it: the buffer is free again
    }
    byte [] whole = {7, 70, 1}
    Print(batch.Add(whole, target))
    Print(!batch.AddRaw(&out[0], 17, target))   // larger than a slot
    Print(batch.AddRaw(&out[0], 0, target))     // an empty datagram fills the last slot
    Print(!batch.AddRaw(&out[0], 1, target))    // full
    Print(batch.Count() == 8)
    Print(sender.SendBatch(batch) == 8)
    Print(batch.Count() == 0)

    // Then a bad destination between two good ones: dropped and counted,
    // the datagrams around it still go.
    out[0] = 41
    batch.AddRaw(&out[0], 1, target)
    batch.AddRaw(&out[0], 1, nowhere)
    out[0] = 42
    batch.AddRaw(&out[0], 1, target)
    Print(sender.SendBatch(batch) == 2)
    Print(batch.Failed() == (long)1)
    Print(batch.Count() == 0)

    // Everything arrives in the order it was queued.
    int [10] sizes = {2, 3, 4, 5, 6, 7, 3, 0, 1, 1}
    int [10] firsts = {1, 2, 3, 4, 5, 6, 7, -1, 41, 42}
    byte [16] into
    UdpEndpoint from
    long when = 0
    bool inOrder = true
    for i : 0; i < 10; i++
    {
        int n = -2
        int spins = 0
        while n == -2 && spins < 2000
        {
            n = receiver.ReceiveRaw(&into[0], 16, from, when)
            if n == -2 { Sleep(0.001) }
            spins++
        }
        if n != sizes[i] || from.Port != sender.Port() { inOrder = false }
        if n > 0 && (int)into[0] != firsts[i] { inOrder = false }
        if i < 6 && (int)into[1] != 100 + i { inOrder = false }
    }
    Print(inOrder)

    // Clear, then a closed socket: nothing goes, the queue stays.
    batch.AddRaw(&out[0], 1, target)
    batch.Clear()
    Print(batch.Count() == 0)
    Print(sender.SendBatch(batch) == 0)
    batch.AddRaw(&out[0], 1, target)
    sender.Close()
    Print(sender.SendBatch(batch) == -1)
    Print(batch.Count() == 1)

    UdpBatch wrong(0, 16)
    Print(!wrong.IsReady())
    Print(!wrong.AddRaw(&out[0], 1, target))
    Print(receiver.SendBatch(wrong) == -1)
    receiver.Close()
}
""")
    run(args.compiler, "batch.dk", "-o", "batch.ll")
    run(args.clang, "batch.ll", "-o", "batch_dk.exe")
    result = run(str(root / "batch_dk.exe"))
    assert result.stdout.splitlines() == ["1"] * 26, result.stdout
    print("UdpBatch: queued datagrams sent in order in one call; bad destinations dropped")

    examples = Path(__file__).resolve().parents[1] / "Examples" / "Networking"
    for role in ("Server", "Client"):
        run(args.compiler, examples / "Ping.dk", examples / f"Ping{role}.dk", "-o", f"{role}.ll")
        run(args.clang, f"{role}.ll", "-o", f"{role}.exe")

    # Start the actual server first. Its first flushed line gives the OS-assigned port.
    with subprocess.Popen([root / "Server.exe"], cwd=root, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as server:
        try:
            ready = Queue()
            Thread(target=lambda: ready.put(server.stdout.readline()), daemon=True).start()
            port = int(ready.get(timeout=10))
            assert 0 < port <= 65535
            client = run(str(root / "Client.exe"), str(port))
            server_out, server_err = server.communicate(timeout=15)
            assert server.returncode == 0, server_err
            assert server_out.splitlines() == ["server received ping and sent pong"], server_out
            assert client.stdout.splitlines() == ["client sent ping", "client received pong"], client.stdout
            print(f"TCP loopback on port {port}: {server_out.strip()}; {client.stdout.strip()}")
        finally:
            if server.poll() is None:
                server.kill()
