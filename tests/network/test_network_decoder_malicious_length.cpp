/// @file test_network_decoder_malicious_length.cpp
/// @brief AUDIT §10.1 / S1 — the snapshot / delta / input decoders must
/// reject an attacker-supplied length or count that exceeds the bytes
/// actually present, BEFORE allocating or looping. A hostile packet with
/// a varuint length of e.g. 2^40 previously drove an unbounded
/// `vector(n)` / `resize(n)` (remote OOM) or a near-infinite loop
/// (remote hang) on an authoritative server. Each case below hand-crafts
/// such a packet and asserts the decoder drops it (returns
/// false/nullopt) and returns promptly — a regression OOMs or is killed
/// by the CTest TIMEOUT.

#include "Check.hpp"

#include <threadmaxx_network/replication.hpp>
#include <threadmaxx_network/delta.hpp>
#include <threadmaxx_network/packets.hpp>

#include <cstdint>
#include <span>
#include <vector>

namespace {

using namespace threadmaxx::network;

constexpr std::uint64_t kHugeLen = std::uint64_t{1} << 40;  // 1 TiB

std::span<const std::byte> view(const std::vector<std::byte>& v) {
    return std::span<const std::byte>{v.data(), v.size()};
}

// Build a single-fragment Snapshot packet whose reassembled body is
// exactly `bodyWriter`'s output. Mirrors SnapshotEncoder's framing.
std::vector<std::byte> craftSnapshotPacket(std::uint32_t snapshotId,
                                           const BitWriter& body) {
    BitWriter pw;
    PacketHeader hdr{};
    hdr.type    = PacketType::Snapshot;
    hdr.session = SessionId{1};
    hdr.tick    = TickId{1};
    hdr.sequence = 1;
    writePacketHeader(pw, hdr);
    pw.writeBits(snapshotId, 32);  // sub-header snapshotId
    pw.writeBits(0, 16);           // fragIdx
    pw.writeBits(1, 16);           // totalFrags == 1 (single fragment)
    pw.writeBytes(body.finish());  // the reassembled "whole" body
    const auto s = pw.finish();
    return std::vector<std::byte>(s.begin(), s.end());
}

} // namespace

int main() {
    // ---- 1. Snapshot with a hostile entityCount (unbounded loop). ----
    {
        BitWriter body;
        body.writeBits(1, 32);          // tick
        body.writeBits(7, 32);          // snapshotId
        body.writeVarUInt(kHugeLen);    // entityCount — malicious
        const auto pkt = craftSnapshotPacket(7, body);

        SnapshotDecoder dec;
        int seen = 0;
        const bool ok = dec.feed(view(pkt),
            [&seen](NetEntityId, BitReader&) { ++seen; });
        CHECK(!ok);          // dropped, not decoded
        CHECK_EQ(seen, 0);   // no entity callback fired
    }

    // ---- 2. Snapshot with a valid count but hostile per-entity size. -
    {
        BitWriter body;
        body.writeBits(1, 32);          // tick
        body.writeBits(9, 32);          // snapshotId
        body.writeVarUInt(1);           // entityCount == 1 (legit)
        body.writeBits(42, 64);         // entity id
        body.writeVarUInt(kHugeLen);    // dataSize — malicious
        const auto pkt = craftSnapshotPacket(9, body);

        SnapshotDecoder dec;
        int seen = 0;
        const bool ok = dec.feed(view(pkt),
            [&seen](NetEntityId, BitReader&) { ++seen; });
        CHECK(!ok);
        CHECK_EQ(seen, 0);   // rejected before the entity callback
    }

    // ---- 3. Delta with a hostile "changed" count (unbounded loop). ---
    {
        DeltaDecoder dec;
        dec.setBaseline(TickId{5}, {});   // empty baseline at tick 5

        BitWriter pw;
        PacketHeader hdr{};
        hdr.type    = PacketType::Delta;
        hdr.session = SessionId{1};
        hdr.tick    = TickId{6};
        hdr.sequence = 1;
        writePacketHeader(pw, hdr);
        pw.writeBits(5, 32);            // base tick — must match baseline
        pw.writeVarUInt(kHugeLen);      // changed — malicious
        const auto s = pw.finish();
        std::vector<std::byte> pkt(s.begin(), s.end());

        int seen = 0;
        const bool ok = dec.feed(view(pkt),
            [&seen](NetEntityId, BitReader&) { ++seen; });
        CHECK(!ok);
        CHECK_EQ(seen, 0);
    }

    // ---- 4. Input payload with a hostile length (readInput). ---------
    {
        BitWriter w;
        w.writeBits(3, 32);             // tick
        w.writeVarUInt(kHugeLen);       // bytes length — malicious
        const auto s = w.finish();
        std::vector<std::byte> buf(s.begin(), s.end());
        BitReader r{view(buf)};
        const auto p = readInput(r);
        CHECK(!p.has_value());          // rejected before resize(sz)
    }

    EXIT_WITH_RESULT();
}
