// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Pre-battle peer RTT probe: a real, repeated round trip between the two cabs.
//
// The matching handshake measures one RTT per peer; one sample cannot size a lookahead, and the
// diagnostics row only repeats that value. This probe sends a small control datagram to each
// room peer on its own cadence (50 ms) and the peer echoes it, so the connection class gets
// genuine repeated samples from the room phase, which is the only window before the first battle
// frame. Nothing here touches the guest: the datagram uses a reserved vport, older builds drop it
// as an unknown vport, and it is never framed as input.
//
// Header-only and clock-free (the caller passes a monotonic microsecond counter), so the cadence,
// freshness, reset and nonce rules are unit-tested without a socket.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace P2PProbe {

// 0xF2F2 is symmetric under byte-order conversion, so the receive path can compare it without
// htons, and it is outside the game's small vport range; the relay uses 0xF1F1.
inline constexpr std::uint16_t kVPort = 0xF2F2;
inline constexpr std::uint32_t kMagic = 0x42525850; // "PXRB"
inline constexpr std::size_t kWireSize = 16;        // magic, nonce, kind, pad
inline constexpr std::uint32_t kIntervalUs = 50000;
// A sample older than this is not evidence about the link now. The room phase may last seconds,
// so only the newest samples count.
inline constexpr std::uint32_t kFreshUs = 2000000;
// An outstanding request older than this is a lost probe, not a slow one.
inline constexpr std::uint32_t kPendingUs = 1000000;
inline constexpr std::size_t kRing = 32;
// A 2v2 member can be known by its advertised and its observed mapping; a few NAT rebinds
// must not fill the table and disable the class for the rest of the room.
inline constexpr std::size_t kMaxPeers = 16;
// One request per peer every 50 ms and a 1 s pending window can leave 20 outstanding per
// peer; size for 8 tracked peers at a slow RTT, with the oldest evicted.
inline constexpr std::size_t kMaxPending = 8 * 20 + 16;

// The datagram's destination vport, in network byte order. kVPort is palindromic, so the same
// value works as sent and as received; a game vport is never this value (the allocator reserves
// it), and an older build simply drops an unknown vport before the guest sees anything.
inline bool IsProbeVPort(std::uint16_t vport_nbo) { return vport_nbo == kVPort; }

enum class Kind : std::uint8_t { kRequest = 1, kReply = 2 };

struct Frame {
    std::uint32_t magic;
    std::uint32_t nonce;
    std::uint8_t kind;
    std::uint8_t pad[7];
};

inline std::array<std::uint8_t, kWireSize> Encode(std::uint32_t nonce, Kind kind) {
    Frame frame{};
    frame.magic = kMagic;
    frame.nonce = nonce;
    frame.kind = static_cast<std::uint8_t>(kind);
    std::array<std::uint8_t, kWireSize> out{};
    std::memcpy(out.data(), &frame, sizeof(frame));
    return out;
}

inline bool Decode(const std::uint8_t* data, std::size_t size, Frame* out) {
    if (data == nullptr || out == nullptr || size < kWireSize) {
        return false;
    }
    std::memcpy(out, data, sizeof(*out));
    if (out->magic != kMagic) {
        return false;
    }
    return out->kind == static_cast<std::uint8_t>(Kind::kRequest) ||
           out->kind == static_cast<std::uint8_t>(Kind::kReply);
}

// One peer's samples, and the nonce table that ties a reply to the request it answers. A reply is
// accepted only for an endpoint we sent that exact nonce to, within kPendingUs, so a late or
// reflected probe cannot be counted. The nonce is a counter, not a secret: a sender that can
// spoof the peer's endpoint *and* has seen the nonce can still answer. This is an advisory
// sizing input, never a trust boundary -- a peer can always echo its own probe instantly and
// understate its RTT.
class Store {
public:
    struct Sample {
        std::uint32_t rtt_us;
        std::uint32_t at_us;
    };
    struct PeerInfo {
        std::uint32_t addr;
        std::uint16_t port;
    };
    // A peer's current evidence. `count == 0` means "known peer, no fresh sample" (unreachable,
    // relay-only, or the probes are being lost): an explicit unknown, never a guess.
    struct View {
        std::uint32_t addr{};
        std::uint16_t port{};
        std::uint32_t count{};  // fresh samples only
        std::uint32_t total{};  // samples in the ring, fresh or not
        std::uint32_t newest_age_us{}; // age of the newest sample, whether fresh or stale
        std::array<std::uint32_t, kRing> rtt_us{};
    };

    void Reset() {
        peers_ = {};
        pending_ = {};
        next_nonce_ = 0;
        overflow_ = false;
    }

    bool AddPeer(std::uint32_t addr, std::uint16_t port) {
        // A room can advertise a member with port 0 (its STUN binding has not registered yet);
        // the identity stays (addr,0) and the send endpoint is learned later.
        if (addr == 0) {
            return false;
        }
        if (FindPeer(addr, port) != nullptr) {
            return true;
        }
        for (Peer& peer : peers_) {
            if (!peer.used) {
                peer = Peer{};
                peer.used = true;
                peer.addr = addr;
                peer.port = port;
                return true;
            }
        }
        overflow_ = true; // a full table is an explicit unknown, not an eviction
        return false;
    }

    void RemovePeer(std::uint32_t addr, std::uint16_t port) {
        Peer* slot = FindPeer(addr, port);
        if (slot == nullptr) {
            return;
        }
        const std::uint8_t index = static_cast<std::uint8_t>(slot - peers_.data());
        *slot = Peer{};
        // The drop that set the flag is not remembered once a slot frees; a sticky flag would
        // disable the class for the rest of the room after one transient join-time overflow.
        overflow_ = false;
        for (Pending& pending : pending_) {
            if (pending.used && pending.peer == index) {
                pending = Pending{};
            }
        }
    }

    std::size_t PeerCount() const {
        std::size_t n = 0;
        for (const Peer& peer : peers_) {
            if (peer.used) {
                ++n;
            }
        }
        return n;
    }

    bool Overflow() const { return overflow_; }

    std::size_t Peers(PeerInfo* out, std::size_t cap) const {
        std::size_t n = 0;
        for (const Peer& peer : peers_) {
            if (!peer.used) {
                continue;
            }
            if (n >= cap) {
                break;
            }
            out[n++] = PeerInfo{peer.addr, peer.port};
        }
        return n;
    }

    std::uint32_t NextNonce() {
        ++next_nonce_;
        if (next_nonce_ == 0) {
            ++next_nonce_; // 0 stays "no request"
        }
        return next_nonce_;
    }

    // `addr/port` name the room peer; `send_addr/send_port` are where the request actually goes
    // (the peer's observed NAT mapping when one is known, else its advertised endpoint). The
    // reply must come from the send endpoint, so an off-path sender needs both the nonce and the
    // mapping to inject a sample.
    void NoteSent(std::uint32_t nonce, std::uint32_t addr, std::uint16_t port,
                  std::uint32_t send_addr, std::uint16_t send_port, std::uint32_t now_us) {
        if (nonce == 0) {
            return;
        }
        const Peer* peer = FindPeer(addr, port);
        if (peer == nullptr) {
            return;
        }
        const std::size_t index = static_cast<std::size_t>(peer - peers_.data());
        Pending* oldest = &pending_[0];
        for (Pending& pending : pending_) {
            if (!pending.used) {
                pending = Pending{true, nonce, static_cast<std::uint8_t>(index), send_addr,
                                  send_port, now_us};
                return;
            }
            if (pending.sent_us < oldest->sent_us) {
                oldest = &pending;
            }
        }
        // A full table at an extreme RTT: evict the oldest request rather than silently dropping
        // this one (the evicted reply would have counted the same link).
        *oldest = Pending{true, nonce, static_cast<std::uint8_t>(index), send_addr, send_port,
                          now_us};
    }

    bool OnReply(std::uint32_t nonce, std::uint32_t from_addr, std::uint16_t from_port,
                 std::uint32_t now_us) {
        for (Pending& pending : pending_) {
            if (!pending.used || pending.nonce != nonce || pending.sent_addr != from_addr ||
                pending.sent_port != from_port) {
                continue;
            }
            if (static_cast<std::uint32_t>(now_us - pending.sent_us) > kPendingUs) {
                pending = Pending{}; // a stale outstanding request is a lost probe
                return false;
            }
            const std::uint32_t rtt_us = static_cast<std::uint32_t>(now_us - pending.sent_us);
            const std::uint8_t index = pending.peer;
            pending = Pending{};
            AddSampleTo(index, rtt_us, now_us);
            return true;
        }
        return false;
    }

    void AddSample(std::uint32_t addr, std::uint16_t port, std::uint32_t rtt_us,
                   std::uint32_t now_us) {
        Peer* slot = FindPeer(addr, port);
        if (slot == nullptr) {
            return; // only a current room peer can contribute
        }
        AddSampleTo(static_cast<std::size_t>(slot - peers_.data()), rtt_us, now_us);
    }

    // Every current peer, with only its fresh samples. `now_us` is a caller-supplied monotonic
    // counter; a zero timestamp means "not yet sampled".
    std::size_t Snapshot(std::uint32_t now_us, View* out, std::size_t cap) const {
        std::size_t n = 0;
        for (const Peer& peer : peers_) {
            if (!peer.used || n >= cap) {
                continue;
            }
            View& view = out[n++];
            view = View{};
            view.addr = peer.addr;
            view.port = peer.port;
            std::uint32_t newest_age = 0xffffffffu;
            for (std::size_t i = 0; i < peer.count; ++i) {
                const Sample& sample = peer.samples[i];
                ++view.total;
                const std::uint32_t age = static_cast<std::uint32_t>(now_us - sample.at_us);
                if (age < newest_age) {
                    newest_age = age;
                }
                if (age <= kFreshUs && view.count < kRing) {
                    view.rtt_us[view.count++] = sample.rtt_us;
                }
            }
            view.newest_age_us = newest_age;
        }
        return n;
    }

private:
    struct Peer {
        bool used{};
        std::uint32_t addr{};
        std::uint16_t port{};
        std::array<Sample, kRing> samples{};
        std::uint8_t count{};
        std::uint8_t next{};
    };
    struct Pending {
        bool used{};
        std::uint32_t nonce{};
        std::uint8_t peer{};
        std::uint32_t sent_addr{};
        std::uint16_t sent_port{};
        std::uint32_t sent_us{};
    };

    void AddSampleTo(std::size_t index, std::uint32_t rtt_us, std::uint32_t now_us) {
        if (index >= peers_.size() || !peers_[index].used) {
            return;
        }
        Peer& peer = peers_[index];
        Sample& sample = peer.samples[peer.next % kRing];
        sample.rtt_us = rtt_us;
        sample.at_us = now_us;
        peer.next = static_cast<std::uint8_t>((peer.next + 1) % kRing);
        if (peer.count < kRing) {
            ++peer.count;
        }
    }

    Peer* FindPeer(std::uint32_t addr, std::uint16_t port) {
        for (Peer& peer : peers_) {
            if (peer.used && peer.addr == addr && peer.port == port) {
                return &peer;
            }
        }
        return nullptr;
    }
    const Peer* FindPeer(std::uint32_t addr, std::uint16_t port) const {
        for (const Peer& peer : peers_) {
            if (peer.used && peer.addr == addr && peer.port == port) {
                return &peer;
            }
        }
        return nullptr;
    }

    std::array<Peer, kMaxPeers> peers_{};
    std::array<Pending, kMaxPending> pending_{};
    std::uint32_t next_nonce_{0};
    bool overflow_{false};
};

// ---- transport-facing engine (socket-free so the real cadence is testable) ----------------
struct Send {
    std::uint32_t addr;   // peer identity for NoteSent
    std::uint16_t port;
    std::uint32_t send_addr; // where the datagram goes (observed mapping when known)
    std::uint16_t send_port;
    std::uint32_t nonce;
    std::uint32_t epoch{}; // the probe store epoch the plan was made in
};

// Resolve a peer's send endpoint: the observed NAT mapping when the handshake learned one, else
// the advertised endpoint. Returns false when there is nothing to send to yet.
using ResolveFn = bool (*)(void* ctx, std::uint32_t addr, std::uint16_t port,
                           std::uint32_t* out_addr, std::uint16_t* out_port);

// One cadence tick: one request per current peer that has a send endpoint. The caller sends each
// frame and calls ConfirmSent only for a datagram that actually left, so a failed send leaves no
// pending nonce behind.
inline std::size_t PlanSends(Store& store, std::uint32_t /*now_us*/, ResolveFn resolve,
                             void* ctx, Send* out, std::size_t cap) {
    if (resolve == nullptr || out == nullptr || cap == 0) {
        return 0;
    }
    std::array<Store::PeerInfo, kMaxPeers> peers{};
    const std::size_t count = store.Peers(peers.data(), peers.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i < count && n < cap; ++i) {
        std::uint32_t send_addr = 0;
        std::uint16_t send_port = 0;
        if (!resolve(ctx, peers[i].addr, peers[i].port, &send_addr, &send_port) || send_addr == 0 ||
            send_port == 0) {
            continue;
        }
        const std::uint32_t nonce = store.NextNonce();
        out[n++] = Send{peers[i].addr, peers[i].port, send_addr, send_port, nonce};
    }
    return n;
}

enum class Action { kNone, kEcho };

// Classify one received probe datagram. A reply is consumed into the store (only for the exact
// nonce and send endpoint); a request from a known room peer asks the caller to echo the nonce.
// Unknown sources and malformed frames do nothing.
inline Action Handle(Store& store, const std::uint8_t* datagram, std::size_t size,
                     std::uint32_t from_addr, std::uint16_t from_port, std::uint32_t now_us,
                     bool known_peer, std::uint32_t* out_nonce) {
    if (datagram == nullptr || out_nonce == nullptr || size < kWireSize || !known_peer) {
        return Action::kNone;
    }
    Frame frame{};
    if (!Decode(datagram, size, &frame)) {
        return Action::kNone;
    }
    if (frame.kind == static_cast<std::uint8_t>(Kind::kReply)) {
        store.OnReply(frame.nonce, from_addr, from_port, now_us);
        return Action::kNone;
    }
    *out_nonce = frame.nonce;
    return Action::kEcho;
}

// The transport-facing engine: the store, the 50 ms cadence, the input-loss window and the relay
// evidence. The socket and the known-peer/observed-mapping rules stay in the transport, which
// passes them in; everything with a decision is here so a fake clock/socket test exercises the
// same code the product runs.
class Engine {
public:
    struct Loss {
        std::uint64_t seen = 0;
        std::uint64_t delivered = 0;
        bool known = false;
    };

    void Reset() {
        store_.Reset();
        last_tick_us_ = 0;
        loss_ = {};
        loss_next_ = 0;
        loss_count_ = 0;
        last_loss_us_ = 0;
        relay_us_ = 0;
    }

    // `observed_alias` is true when the endpoint is the peer's observed NAT mapping rather than
    // its room identity: the identity owns the samples and resolves the alias at send time.
    bool AddPeer(std::uint32_t addr, std::uint16_t port, bool observed_alias = false) {
        if (observed_alias) {
            return true; // a send target, not a second peer
        }
        return store_.AddPeer(addr, port);
    }
    void RemovePeer(std::uint32_t addr, std::uint16_t port) { store_.RemovePeer(addr, port); }
    // The matching handshake's one genuine RTT joins the peer's ring; repeated probes fill it.
    void AddSample(std::uint32_t addr, std::uint16_t port, std::uint32_t rtt_us,
                   std::uint32_t now_us) {
        store_.AddSample(addr, port, rtt_us, now_us);
    }
    std::size_t PeerCount() const { return store_.PeerCount(); }
    std::size_t Peers(Store::PeerInfo* out, std::size_t cap) const {
        return store_.Peers(out, cap);
    }
    bool PeerOverflow() const { return store_.Overflow(); }
    std::size_t Snapshot(std::uint32_t now_us, Store::View* out, std::size_t cap) const {
        return store_.Snapshot(now_us, out, cap);
    }

    // One cadence tick; the 50 ms gate is the probe policy, not the caller's.
    std::size_t Tick(std::uint32_t now_us, ResolveFn resolve, void* ctx, Send* out,
                     std::size_t cap) {
        if (last_tick_us_ != 0 &&
            static_cast<std::uint32_t>(now_us - last_tick_us_) < kIntervalUs) {
            return 0;
        }
        last_tick_us_ = now_us;
        return PlanSends(store_, now_us, resolve, ctx, out, cap);
    }

    // Call after the datagram was accepted by the socket: binds the nonce to the send endpoint
    // and starts the pending clock. A failed send is never confirmed, so its nonce is not
    // outstanding and a spoofed reply cannot answer a request that was never sent.
    void ConfirmSent(const Send& send, std::uint32_t now_us) {
        store_.NoteSent(send.nonce, send.addr, send.port, send.send_addr, send.send_port, now_us);
    }

    Action HandleDatagram(const std::uint8_t* datagram, std::size_t size, std::uint32_t from_addr,
                          std::uint16_t from_port, std::uint32_t now_us, bool known_peer,
                          std::uint32_t* out_nonce) {
        return Handle(store_, datagram, size, from_addr, from_port, now_us, known_peer,
                      out_nonce);
    }

    // Fed once a second from the transport's input counters.
    void LossSample(std::uint64_t seen, std::uint64_t delivered, std::uint32_t now_us) {
        if (last_loss_us_ != 0 && static_cast<std::uint32_t>(now_us - last_loss_us_) < 1000000) {
            return;
        }
        last_loss_us_ = now_us;
        loss_[loss_next_ % loss_.size()] = {seen, delivered};
        loss_next_ = (loss_next_ + 1) % loss_.size();
        if (loss_count_ < loss_.size()) {
            ++loss_count_;
        }
    }
    Loss LossWindow() const {
        Loss out{};
        if (loss_count_ >= 2) {
            const auto& first =
                loss_[(loss_next_ + loss_.size() - loss_count_) % loss_.size()];
            const auto& last = loss_[(loss_next_ + loss_.size() - 1) % loss_.size()];
            if (last.first > first.first) {
                out.seen = last.first - first.first;
                out.delivered = last.second - first.second;
                out.known = true;
            }
        }
        return out;
    }

    void NoteRelay(std::uint32_t now_us) { relay_us_ = now_us; }
    bool RelayRecent(std::uint32_t now_us) const {
        return relay_us_ != 0 && static_cast<std::uint32_t>(now_us - relay_us_) <= kFreshUs;
    }

private:
    Store store_{};
    std::uint32_t last_tick_us_{0};
    std::array<std::pair<std::uint64_t, std::uint64_t>, 5> loss_{};
    std::size_t loss_next_{0};
    std::size_t loss_count_{0};
    std::uint32_t last_loss_us_{0};
    std::uint32_t relay_us_{0};
};

// The transport-shaped probe policy. Everything the transport decides -- when to send, what is
// echoed and at what rate, how an endpoint update rekeys a member, when the loss counters are
// read -- lives here, so a test with a fake rewrite table, fake socket and fake clock exercises
// the same decisions the product makes; p2p_sockets.cpp only supplies the callbacks.
class Host {
public:
    struct Ops {
        void* ctx{};
        // Send one probe datagram; true when the socket accepted it.
        bool (*send)(void*, std::uint32_t addr, std::uint16_t port, std::uint32_t nonce,
                     Kind kind){};
        // Every rewrite source currently pointing at (addr,port): the member's previous
        // endpoints (an endpoint update or a learned mapping), so a rekey can retire them.
        std::size_t (*aliases)(void*, std::uint32_t addr, std::uint16_t port, Store::PeerInfo* out,
                               std::size_t cap){};
    };

    using Loss = Engine::Loss;

    Host() = default;
    explicit Host(Ops ops) : ops_(ops) {}

    void SetOps(Ops ops) { ops_ = ops; }

    // A member is added by the endpoint the matching layer names. Add first, then retire any
    // older endpoint of the same member (a server-pushed rebind redirects old -> new): if the
    // table is full, the old identity is kept rather than losing both, and the refused endpoint
    // is remembered so a later free slot can recover it (Overflow stays true until then).
    bool AddMember(std::uint32_t addr, std::uint16_t port) {
        if (!engine_.AddPeer(addr, port, false)) {
            RememberPending(addr, port);
            return false;
        }
        ForgetPending(addr, port);
        RetireAliases(addr, port);
        DrainPending();
        return true;
    }
    void RemoveMember(std::uint32_t addr, std::uint16_t port) {
        engine_.RemovePeer(addr, port);
        ForgetPending(addr, port);
        RetireAliases(addr, port);
        DrainPending();
    }
    std::uint32_t Epoch() const { return epoch_.load(std::memory_order_acquire); }
    void Reset() {
        engine_.Reset();
        rates_ = {};
        pending_ = {};
        pending_count_ = 0;
        pending_dropped_ = false;
        last_sample_us_.store(0, std::memory_order_relaxed);
        epoch_.fetch_add(1, std::memory_order_release);
    }

    // The transport passes its per-tick target snapshot (identity -> send endpoint), so no
    // rewrite lookup happens under the caller's probe lock. Plan and confirm are split so the
    // transport can send outside the probe lock.
    std::size_t Plan(std::uint32_t now_us, ResolveFn resolve, void* ctx, Send* out,
                     std::size_t cap) {
        const std::size_t planned = engine_.Tick(now_us, resolve, ctx, out, cap);
        const std::uint32_t epoch = Epoch();
        for (std::size_t i = 0; i < planned; ++i) {
            out[i].epoch = epoch;
        }
        return planned;
    }
    void Confirm(const Send& send, std::uint32_t now_us) {
        // A room reset between Plan and Confirm must not bind the old nonce into the new store.
        if (send.epoch != Epoch()) {
            return;
        }
        engine_.ConfirmSent(send, now_us);
    }

    std::size_t Tick(std::uint32_t now_us, ResolveFn resolve, void* ctx, Send* out,
                     std::size_t cap) {
        const std::size_t planned = Plan(now_us, resolve, ctx, out, cap);
        std::size_t sent = 0;
        for (std::size_t i = 0; i < planned; ++i) {
            if (ops_.send && ops_.send(ops_.ctx, out[i].send_addr, out[i].send_port, out[i].nonce,
                                       Kind::kRequest)) {
                Confirm(out[i], now_us);
                ++sent;
            }
        }
        return sent;
    }

    // Decide what to do with one probe body. No send happens here, so the caller can release the
    // probe lock before the socket call.
    Action PrepareReply(const std::uint8_t* body, std::size_t size, std::uint32_t from_addr,
                        std::uint16_t from_port, std::uint32_t now_us, bool known,
                        std::uint32_t* out_nonce) {
        if (!known || out_nonce == nullptr) {
            return Action::kNone;
        }
        *out_nonce = 0;
        const Action action =
            engine_.HandleDatagram(body, size, from_addr, from_port, now_us, true, out_nonce);
        if (action != Action::kEcho || !EchoAllowed(now_us, from_addr, from_port)) {
            return Action::kNone;
        }
        return Action::kEcho;
    }

    // `known` is the transport's known-room-peer decision; only a known peer can be answered and
    // only at a bounded rate, so a member cannot use the probe as an amplifier.
    Action Handle(const std::uint8_t* body, std::size_t size, std::uint32_t from_addr,
                  std::uint16_t from_port, std::uint32_t now_us, bool known) {
        std::uint32_t nonce = 0;
        if (PrepareReply(body, size, from_addr, from_port, now_us, known, &nonce) !=
            Action::kEcho) {
            return Action::kNone;
        }
        if (ops_.send && !ops_.send(ops_.ctx, from_addr, from_port, nonce, Kind::kReply)) {
            return Action::kNone;
        }
        return Action::kEcho;
    }

    // A cheap gate before the transport reads its input counters on every datagram.
    bool SampleDue(std::uint32_t now_us) const {
        const std::uint32_t last = last_sample_us_.load(std::memory_order_relaxed);
        return last == 0 || static_cast<std::uint32_t>(now_us - last) >= 1000000;
    }
    void LossSample(std::uint64_t seen, std::uint64_t delivered, std::uint32_t now_us) {
        LossSample(seen, delivered, now_us, Epoch());
    }
    // `epoch` is read before the transport scans its input counters; a room reset between the
    // scan and this call discards the snapshot instead of admitting it into the new window.
    void LossSample(std::uint64_t seen, std::uint64_t delivered, std::uint32_t now_us,
                    std::uint32_t epoch) {
        if (epoch != Epoch() || !SampleDue(now_us)) {
            return;
        }
        std::uint32_t expected = last_sample_us_.load(std::memory_order_relaxed);
        if (!last_sample_us_.compare_exchange_strong(expected, now_us,
                                                     std::memory_order_relaxed)) {
            return; // another caller sampled this second
        }
        if (epoch != Epoch()) {
            return; // a reset raced the CAS; do not record the pre-reset snapshot
        }
        engine_.LossSample(seen, delivered, now_us);
    }

    void AddSample(std::uint32_t addr, std::uint16_t port, std::uint32_t rtt_us,
                   std::uint32_t now_us) {
        engine_.AddSample(addr, port, rtt_us, now_us);
    }
    void NoteRelay(std::uint32_t now_us) { engine_.NoteRelay(now_us); }
    bool RelayRecent(std::uint32_t now_us) const { return engine_.RelayRecent(now_us); }
    Engine::Loss LossWindow() const { return engine_.LossWindow(); }
    std::size_t Snapshot(std::uint32_t now_us, Store::View* out, std::size_t cap) const {
        return engine_.Snapshot(now_us, out, cap);
    }
    std::size_t Peers(Store::PeerInfo* out, std::size_t cap) const {
        return engine_.Peers(out, cap);
    }
    std::size_t PeerCount() const { return engine_.PeerCount(); }
    bool Overflow() const { return pending_dropped_ || pending_count_ > 0 || engine_.PeerOverflow(); }

private:
    void RetireAliases(std::uint32_t addr, std::uint16_t port) {
        if (ops_.aliases == nullptr) {
            return;
        }
        std::array<Store::PeerInfo, kMaxPeers> aliases{};
        const std::size_t n = ops_.aliases(ops_.ctx, addr, port, aliases.data(), aliases.size());
        for (std::size_t i = 0; i < n; ++i) {
            // Never retire the identity we just added, even if a self-redirect is published.
            if (aliases[i].addr == addr && aliases[i].port == port) {
                continue;
            }
            engine_.RemovePeer(aliases[i].addr, aliases[i].port);
            ForgetPending(aliases[i].addr, aliases[i].port);
        }
    }

    // A member refused because the table was full is remembered and retried when a slot frees;
    // until then Overflow() keeps the class an explicit unknown. Bounded by kMaxPeers.
    void RememberPending(std::uint32_t addr, std::uint16_t port) {
        for (std::size_t i = 0; i < pending_count_; ++i) {
            if (pending_[i].addr == addr && pending_[i].port == port) {
                return;
            }
        }
        if (pending_count_ < pending_.size()) {
            pending_[pending_count_++] = Store::PeerInfo{addr, port};
        } else {
            pending_dropped_ = true; // a refused member we could not even remember
        }
    }
    void ForgetPending(std::uint32_t addr, std::uint16_t port) {
        std::size_t out = 0;
        for (std::size_t i = 0; i < pending_count_; ++i) {
            if (pending_[i].addr == addr && pending_[i].port == port) {
                continue;
            }
            pending_[out++] = pending_[i];
        }
        pending_count_ = out;
    }
    void DrainPending() {
        for (std::size_t i = 0; i < pending_count_;) {
            const Store::PeerInfo pending = pending_[i];
            if (!engine_.AddPeer(pending.addr, pending.port, false)) {
                ++i;
                continue;
            }
            pending_[i] = pending_[--pending_count_];
            RetireAliases(pending.addr, pending.port);
        }
    }

    // 100 replies per source endpoint per second, in a small fixed table. Called under the
    // transport's probe lock and tested here, so the table has exactly one owner.
    bool EchoAllowed(std::uint32_t now_us, std::uint32_t addr, std::uint16_t port) {
        const std::uint32_t now_ms = now_us / 1000;
        Bucket* oldest = &rates_[0];
        for (Bucket& bucket : rates_) {
            if (!bucket.used || (bucket.addr == addr && bucket.port == port)) {
                if (!bucket.used || now_ms - bucket.start_ms >= 1000) {
                    bucket = Bucket{true, addr, port, now_ms, 1};
                    return true;
                }
                if (bucket.count >= kEchoPerSecond) {
                    return false;
                }
                ++bucket.count;
                return true;
            }
            if (bucket.start_ms < oldest->start_ms) {
                oldest = &bucket;
            }
        }
        // A full table of live buckets: reclaim the oldest window rather than grow.
        *oldest = Bucket{true, addr, port, now_ms, 1};
        return true;
    }

    struct Bucket {
        bool used{};
        std::uint32_t addr{};
        std::uint16_t port{};
        std::uint32_t start_ms{};
        std::uint32_t count{};
    };
    static constexpr std::uint32_t kEchoPerSecond = 100;

    Ops ops_{};
    Engine engine_{};
    std::array<Bucket, 8> rates_{};
    std::atomic<std::uint32_t> last_sample_us_{0};
    std::atomic<std::uint32_t> epoch_{0};
    std::array<Store::PeerInfo, kMaxPeers> pending_{};
    std::size_t pending_count_{0};
    bool pending_dropped_{false};
};

} // namespace P2PProbe
