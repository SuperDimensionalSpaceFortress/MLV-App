// LJ92-PRED1-FAST-PATH-1: pipeline_tests entry for the predictor-1 bit-reader equality self-test.
//
// The self-test lives in tests/console/lj92_pred1_reader_tool.cpp (the same file also builds the standalone bench / scaling
// tool). Including it here, with its main() left out, runs the whole self-test in the suite CI runs: the legacy and the u64
// reader must return identical codes and identical samples on every in-tree fixture frame, on lj92-conformant synthetic
// streams, on 0xFF-stuffed / marker / bit-flipped / truncated entropy, and the u64 reader must be taken on every eligible
// layout and refused on a table naming an SSSS above 16.
//
// It sits in pipeline_tests (not console_tests) because only pipeline_tests links src/mlv/liblj92/lj92.c.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#define LJ92_PRED1_READER_TOOL_NO_MAIN 1
#include "../console/lj92_pred1_reader_tool.cpp"

#include <iterator>

TEST(Lj92Pred1Reader, U64ReaderMatchesLegacyReaderOnFixturesAndSyntheticStreams)
{
    const QString root = find_repo_root();
    ASSERT_TRUE(!root.isEmpty());
    ASSERT_EQ(run_selftest(root.toStdString(), 20261120u), 0);
}

// ------------------------------------------------------------------------------------------------------------------------
// LJ92-PRED1-DECODER-TEST-HARDENING-1 (Grok #870 G4(a), #880 advisory A2). The self-test's generated "L16" tables top out
// at 6-bit codes (#880 adversary A5 / opus H4), so no 16-bit code ever ran through the u64 reader. This stream is built BY
// HAND: the DHT bytes below are literal, the entropy bytes are literal, and every expected sample is computed in the
// comment next to it. Nothing here comes from an encoder.
//
// DHT (class 0, id 0): counts L1=1, L2=1, L3..L15=0, L16=2; symbols in order 0, 1, 15, 16. Canonical codes:
//   SSSS 0  -> "0"                                  (length 1)
//   SSSS 1  -> "10"                                 (length 2)
//   SSSS 15 -> "1100000000000000" = 0xC000          (length 16, the longest code; + 15 extra bits)
//   SSSS 16 -> "1100000000000001" = 0xC001          (length 16; no extra bits, difference 32768: lj92.c:391-392 builds that
//                                                    lookup entry, lj92.c:475-477 is the SLOW_HUFF twin)
// Kraft sum 1/2 + 1/4 + 2/65536 < 1, so the all-ones code stays free.
//
// Picture: 16-bit, 13 x 1, one component, predictor 1 (Px = left sample; the first sample predicts from 1 << 15 = 32768).
//   sample  SSSS  diff     bits used  stream bits   value (u16)
//   s0..s7  1     +1       2+1 each   0..23         32769 .. 32776
//   s8      15    +16385   16+15      24..54        32776 + 16385          = 49161
//   s9      16    +32768   16         55..70        49161 + 32768 - 65536  = 16393
//   s10     15    -20000   16+15      71..101       16393 - 20000 + 65536  = 61929   (extra bits -20000 + 32767 = 12767)
//   s11     15    +30000   16+15      102..132      61929 + 30000 - 65536  = 26393
//   s12     0     0        1          133           26393
// 134 bits, padded with 1 bits to 17 bytes; no byte is 0xFF, so nothing is stuffed. Then EOI (FF D9).
//
// Where the u64 reader refills (lj92.c:642: refill when fewer than 32 bits remain; lj92.c:606-619: an 8-byte bulk load when
// 8 bytes remain and none is 0xFF, crediting (63 - cnt) >> 3 bytes; lj92.c:623-629: otherwise byte by byte while cnt <= 56):
//   s0 enters with 0 bits: bulk, 7 bytes credited (stream bits 0..55), cnt 56.
//   s8 enters with exactly 32 bits (56 - 24): NO refill, and its 16-bit code plus 15 extra bits use 31 of the 32 -- the
//      worst case the u64 reader's one-refill-per-symbol rule allows (lj92.c:589).
//   s9 enters with 1 bit: bulk refill credits bytes 7..13 (stream bits 56..111). Its 16-bit SSSS-16 code starts on stream
//      bit 55, the last bit credited before the refill: the code straddles the refill boundary at code bit 1.
//   s11 enters with 10 bits: only 5 bytes remain (8 bytes would reach past the payload), so the refill is BYTE-WISE. Its
//      16-bit SSSS-15 code starts on stream bit 102, ten bits before the boundary at bit 112: code and extra bits straddle it.
// kHandEntryBits below restates that arithmetic and the test checks it against the literal bytes, so a stream edit that
// moves the boundary fails here instead of silently testing something easier.
//
// What proves SSSS 15 and SSSS 16 ran: no getter counts symbols, so it is the expected output. s8, s10 and s11 decode right
// only through the 16-bit SSSS-15 lookup-table fallback entry (code length 16 + 15 > 16 lookup bits, lj92.c:403-404) and its
// extra-bit read; s9 decodes right only through the SSSS-16 direct entry. The longest code (16) is asserted from the literal
// DHT counts and by the 16-bit codes decoding; lj92_get_last_huff_max_ssss() must report the largest symbol, 16.
namespace {

const uint8_t kHandBoundaryStream[] = {
    0xFF, 0xD8,                                                                  // SOI
    0xFF, 0xC4, 0x00, 0x17, 0x00,                                                // DHT, length 23, class 0 id 0
    1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2,                              //   counts L1..L16
    0, 1, 15, 16,                                                                //   symbols
    0xFF, 0xC3, 0x00, 0x0B, 0x10, 0x00, 0x01, 0x00, 0x0D, 0x01, 0x01, 0x11, 0x00, // SOF3: 16 bit, 1 row, 13 columns, 1 comp
    0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00,                  // SOS: 1 comp, predictor 1
    0xB6, 0xDB, 0x6D, 0xC0, 0x00, 0x80, 0x03, 0x80, 0x03, 0x80, 0x00, 0xC7, 0x7F, 0x00, 0x03, 0xA9, 0x83, // entropy
    0xFF, 0xD9,                                                                  // EOI
};
const size_t kHandEntropyStart = 2 + 25 + 13 + 10;   // SOI + DHT segment + SOF3 segment + SOS segment
const size_t kHandDhtCountsAt = 2 + 5;               // the 16 code-length counts follow FF C4 len(2) class/id
const int kHandWidth = 13;
const uint16_t kHandExpected[kHandWidth] = {
    32769, 32770, 32771, 32772, 32773, 32774, 32775, 32776, 49161, 16393, 61929, 26393, 26393,
};
// Bits each sample uses (code + extra), and the bits the u64 reader holds when each sample's nextdiff starts.
const int kHandBitsUsed[kHandWidth] = { 3, 3, 3, 3, 3, 3, 3, 3, 31, 16, 31, 31, 1 };
const int kHandEntryBits[kHandWidth] = { 0, 53, 50, 47, 44, 41, 38, 35, 32, 1, 41, 10, 27 };

// The 134 entropy bits the table above spells, MSB first: the code and extra bits of every sample, in order.
std::string hand_entropy_bits()
{
    std::string s;
    auto put = [&](uint32_t v, int n) { for (int i = n - 1; i >= 0; i--) s.push_back(((v >> i) & 1u) ? '1' : '0'); };
    for (int k = 0; k < 8; k++) { put(0x2u, 2); put(1u, 1); }   // SSSS 1 "10", extra "1" (+1)
    put(0xC000u, 16); put(16385u, 15);                           // SSSS 15, +16385
    put(0xC001u, 16);                                            // SSSS 16
    put(0xC000u, 16); put(12767u, 15);                           // SSSS 15, -20000 -> 12767
    put(0xC000u, 16); put(30000u, 15);                           // SSSS 15, +30000
    put(0u, 1);                                                  // SSSS 0
    return s;
}

// Restatement of the u64 reader's refill rule (lj92.c:601-633, 642) over the literal bytes: the bits held when each sample
// starts, and how each refill ran (0 none, 1 bulk, 2 byte-wise). The entropy payload runs to the end of the stream.
void model_u64_refills(std::vector<int> & entry_bits, std::vector<int> & refill_kind, std::vector<int> & credited_before)
{
    const uint8_t * data = kHandBoundaryStream + kHandEntropyStart;
    const int datalen = (int)(sizeof(kHandBoundaryStream) - kHandEntropyStart);
    int ix = 0, cnt = 0, consumed = 0;
    for (int k = 0; k < kHandWidth; k++)
    {
        entry_bits.push_back(cnt);
        credited_before.push_back(consumed + cnt);
        int kind = 0;
        if (cnt < 32)
        {
            bool ff = false;
            if (datalen - ix >= 8) for (int j = 0; j < 8; j++) ff = ff || data[ix + j] == 0xFF;
            if (datalen - ix >= 8 && !ff) { const int n = (63 - cnt) >> 3; cnt += 8 * n; ix += n; kind = 1; }
            else
            {
                while (cnt <= 56)
                {
                    const int byte = ix < datalen ? data[ix] : 0;
                    ix = std::min(datalen, ix + (byte == 0xFF ? 2 : 1));
                    cnt += 8;
                }
                kind = 2;
            }
        }
        refill_kind.push_back(kind);
        cnt -= kHandBitsUsed[k];
        consumed += kHandBitsUsed[k];
    }
}

Bytes hand_stream() { return Bytes(std::begin(kHandBoundaryStream), std::end(kHandBoundaryStream)); }

} // namespace

TEST(Lj92Pred1Reader, HandBuiltSixteenBitDhtWithSsss15And16AcrossTheU64RefillBoundary)
{
    // The literal stream is what the table says: the DHT's longest code length is 16 (two codes there), its symbols are
    // 0, 1, 15, 16, and the entropy bytes are the hand-listed bits padded with 1s.
    const Bytes stream = hand_stream();
    int longest = 0;
    for (int len = 1; len <= 16; len++) if (stream[kHandDhtCountsAt + (size_t)len - 1] != 0) longest = len;
    ASSERT_EQ(16, longest);
    ASSERT_EQ(2, (int)stream[kHandDhtCountsAt + 15]);
    ASSERT_EQ(15, (int)stream[kHandDhtCountsAt + 16 + 2]);
    ASSERT_EQ(16, (int)stream[kHandDhtCountsAt + 16 + 3]);
    std::string bits = hand_entropy_bits();
    ASSERT_EQ(134, (int)bits.size());
    while (bits.size() % 8u) bits.push_back('1');
    const size_t entropy_len = sizeof(kHandBoundaryStream) - kHandEntropyStart - 2;
    ASSERT_EQ(bits.size() / 8u, entropy_len);
    for (size_t i = 0; i < entropy_len; i++)
    {
        int byte = 0;
        for (int b = 0; b < 8; b++) byte = (byte << 1) | (bits[i * 8u + (size_t)b] == '1' ? 1 : 0);
        ASSERT_EQ(byte, (int)stream[kHandEntropyStart + i]);
        ASSERT_NE(0xFF, byte);   // nothing stuffed, so the bit offsets in the comment are byte offsets * 8
    }
    int used_total = 0;
    for (int k = 0; k < kHandWidth; k++) used_total += kHandBitsUsed[k];
    ASSERT_EQ(134, used_total);

    // The refill boundary falls where the comment says.
    std::vector<int> entry, kind, credited;
    model_u64_refills(entry, kind, credited);
    for (int k = 0; k < kHandWidth; k++) ASSERT_EQ(kHandEntryBits[k], entry[(size_t)k]);
    ASSERT_EQ(0, kind[8]);                                // s8: entered at exactly 32 bits, no refill, uses 31 of them
    ASSERT_EQ(32, entry[8]);
    ASSERT_EQ(31, kHandBitsUsed[8]);
    ASSERT_EQ(1, kind[9]);                                // s9 (SSSS 16): bulk refill, code starts 1 bit before it
    ASSERT_EQ(56, credited[9]);
    ASSERT_EQ(2, kind[11]);                               // s11 (SSSS 15): byte-wise refill, code starts 10 bits before it
    ASSERT_EQ(112, credited[11]);
    int start_bit = 0;
    for (int k = 0; k < 11; k++) start_bit += kHandBitsUsed[k];
    ASSERT_EQ(102, start_bit);
    ASSERT_TRUE(start_bit < credited[11] && start_bit + kHandBitsUsed[11] > credited[11]);

    const std::vector<uint16_t> expected(kHandExpected, kHandExpected + kHandWidth);

    // (a) + (b): the u64 reader takes this stream and returns the hand-computed samples.
    const DecodeInfo fast = decode_copy(stream, false);
    ASSERT_EQ(LJ92_ERROR_NONE, fast.open_ret);
    ASSERT_EQ(LJ92_ERROR_NONE, fast.ret);
    ASSERT_EQ(kHandWidth, fast.width);
    ASSERT_EQ(1, fast.height);
    ASSERT_EQ(16, fast.bits);
    ASSERT_EQ(1, fast.components);
    ASSERT_EQ(1, fast.predictor);
    ASSERT_EQ(1, fast.eligible);
    ASSERT_EQ(1, fast.fast_active);
    ASSERT_EQ(1, fast.u64_active);
    ASSERT_EQ(16, fast.max_ssss);
    ASSERT_EQ((size_t)kHandWidth, fast.samples.size());
    if (fast.samples.size() != (size_t)kHandWidth) return;   // minitest asserts do not return; never index past the vector
    for (int k = 0; k < kHandWidth; k++) ASSERT_EQ((int)expected[(size_t)k], (int)fast.samples[(size_t)k]);

    // (c) the legacy 16-bit-pair reader on the same predictor-1 fast path gives the same samples.
    const DecodeInfo legacy = decode_copy(stream, true);
    ASSERT_EQ(LJ92_ERROR_NONE, legacy.ret);
    ASSERT_EQ(1, legacy.fast_active);
    ASSERT_EQ(0, legacy.u64_active);
    ASSERT_EQ(16, legacy.max_ssss);
    ASSERT_TRUE(legacy.samples == fast.samples);
    ASSERT_TRUE(legacy.samples == expected);

    // (c) the generic scan (an identity linearize table keeps it off the predictor-1 fast path, lj92.c:831) gives them too.
    Bytes copy(stream);
    lj92 h = nullptr;
    int w = 0, hh = 0, bd = 0, comps = 0;
    const int generic_open = lj92_open(&h, copy.data(), (int)copy.size(), &w, &hh, &bd, &comps);
    ASSERT_EQ(LJ92_ERROR_NONE, generic_open);
    if (generic_open != LJ92_ERROR_NONE) return;
    std::vector<uint16_t> identity(65536u);
    for (size_t v = 0; v < identity.size(); v++) identity[v] = (uint16_t)v;
    std::vector<uint16_t> generic((size_t)kHandWidth, 0xA5A5u);
    const int generic_ret = lj92_decode(h, generic.data(), (int)generic.size(), 0, identity.data(), (int)identity.size());
    const int generic_eligible = lj92_get_last_pred1_fast_path_eligible();
    const int generic_fast = lj92_get_last_pred1_fast_path_active();
    const int generic_linearize = lj92_get_last_linearize_active();
    lj92_close(h);
    ASSERT_EQ(LJ92_ERROR_NONE, generic_ret);
    ASSERT_EQ(0, generic_eligible);
    ASSERT_EQ(0, generic_fast);
    ASSERT_EQ(1, generic_linearize);
    ASSERT_TRUE(generic == expected);
}
