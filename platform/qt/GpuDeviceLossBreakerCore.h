/*!
 * \file GpuDeviceLossBreakerCore.h
 * \brief The pure half of the GPU device-loss circuit breaker
 *        (GPU-DEVICE-LOSS-SELF-HEAL-1, owner spec r2 Part 4): the window and
 *        threshold, the fault-injection spec, the profile key, the recent-loss
 *        record and its text form, the identity-change rule and the notice
 *        texts. No Qt and no CUDA, so console_tests compiles it directly
 *        (tests/console/test_gpu_device_loss_breaker.cpp).
 *
 * Rule: two device losses within kWindowMs on the same GPU + driver + clip
 * profile set the persisted safe-start flag. The notices never ask the user to
 * reboot or restart (owner spec r2); the event is recorded in telemetry.
 */
#ifndef GPU_DEVICE_LOSS_BREAKER_CORE_H
#define GPU_DEVICE_LOSS_BREAKER_CORE_H

#include "GpuFieldTelemetryCore.h"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace GpuDeviceLossBreakerCore
{

constexpr long long kWindowMs = 600000;
constexpr int kThreshold = 2;
constexpr std::size_t kMaxRecent = 8;

constexpr const char * kEnvFaultInject = "MLVAPP_GPU_FAULT_INJECT";
constexpr const char * kEnvSafeStart = "MLVAPP_GPU_SAFE_START";
constexpr const char * kFaultInjectSite = "MLVAPP_GPU_FAULT_INJECT";

constexpr const char * kKeySafeStartEnabled = "GpuDeviceLoss/SafeStartEnabled";
constexpr const char * kKeySafeStartGlRenderer = "GpuDeviceLoss/SafeStartGlRenderer";
constexpr const char * kKeySafeStartDriver = "GpuDeviceLoss/SafeStartDriver";
constexpr const char * kKeySafeStartClipProfile = "GpuDeviceLoss/SafeStartClipProfile";
constexpr const char * kKeySafeStartSetUtc = "GpuDeviceLoss/SafeStartSetUtc";
constexpr const char * kKeyRecentLosses = "GpuDeviceLoss/RecentLosses";
/* Every SafeStart* key: what a clear removes (RecentLosses is kept). */
constexpr const char * kSafeStartKeys[] = {kKeySafeStartEnabled, kKeySafeStartGlRenderer, kKeySafeStartDriver,
                                           kKeySafeStartClipProfile, kKeySafeStartSetUtc};

/* %1 = the CUDA code name. */
constexpr const char * kNoticeSession =
    "GPU playback stopped after a graphics driver fault (%1). Playback continues on the CPU for this session.";
constexpr const char * kNoticeFlagSet =
    "GPU playback stopped after a graphics driver fault (%1). Playback continues on the CPU. Faults repeated on "
    "this GPU and driver, so the next launch also starts on the CPU until the driver changes or the CUDA playback "
    "preset is turned on again.";
constexpr const char * kNoticeStartup =
    "Playback starts on the CPU after repeated graphics driver faults on this GPU and driver. Turn on the CUDA "
    "playback preset (Performance profiling) to try the GPU again.";

inline const char * cudaNameForCode(int code)
{
    switch (code)
    {
    case 700: return "cudaErrorIllegalAddress";
    case 702: return "cudaErrorLaunchTimeout";
    case 719: return "cudaErrorLaunchFailure";
    case 999: return "cudaErrorUnknown";
    default: return "cudaErrorUnknown";
    }
}

/* "<template>" with %1 replaced by `codeName`. */
inline std::string noticeText(const char * tmpl, const std::string & codeName)
{
    std::string out = tmpl ? tmpl : "";
    const std::size_t at = out.find("%1");
    if (at != std::string::npos) out.replace(at, 2, codeName);
    return out;
}

struct FaultInject
{
    bool armed = false;
    int code = 0;
    long long n = 0; /* the n-th successful run stage (1-based) */
};

/* "<code>@<n>": code one of 700, 702, 719, 999; n >= 1. Anything else
 * (unset, empty, junk, another code, n < 1) is disarmed. */
inline FaultInject parseFaultInject(const char * value)
{
    FaultInject disarmed;
    if (!value) return disarmed;
    while (*value == ' ' || *value == '\t') ++value;
    const char * at = std::strchr(value, '@');
    if (!at || at == value) return disarmed;
    char * end = nullptr;
    const long code = std::strtol(value, &end, 10);
    if (end != at) return disarmed;
    if (code != 700 && code != 702 && code != 719 && code != 999) return disarmed;
    const char * nText = at + 1;
    if (*nText < '0' || *nText > '9') return disarmed;
    const long long n = std::strtoll(nText, &end, 10);
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
    if (*end != '\0' || n < 1) return disarmed;
    FaultInject armed;
    armed.armed = true;
    armed.code = static_cast<int>(code);
    armed.n = n;
    return armed;
}

/* MLVAPP_GPU_SAFE_START: "clear", case-insensitive, with surrounding ASCII
 * whitespace ignored (the GpuFieldTelemetryCore::parseEnabled convention; a
 * trailing space from `set X=clear ` is a real Windows trap). Any other word,
 * empty or unset is not a clear. */
inline bool safeStartClearRequested(const char * value)
{
    if (!value) return false;
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; };
    const char * begin = value;
    while (*begin && space(*begin)) ++begin;
    const char * end = begin + std::strlen(begin);
    while (end > begin && space(end[-1])) --end;
    static const char kClear[] = "clear";
    if (static_cast<std::size_t>(end - begin) != sizeof(kClear) - 1) return false;
    for (std::size_t i = 0; i < sizeof(kClear) - 1; ++i)
    {
        char c = begin[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != kClear[i]) return false;
    }
    return true;
}

inline std::string keyPart(const std::string & text)
{
    const std::string s = GpuFieldTelemetryCore::sanitize(text, 96);
    return s.empty() ? std::string("unknown") : s;
}

/* The clip half of the key; "unknown" before any clip was opened (w or h <= 0). */
inline std::string clipProfile(int width, int height, int bitsPerPixel, bool compressed)
{
    if (width <= 0 || height <= 0) return "unknown";
    return std::to_string(width) + "x" + std::to_string(height) + "x" + std::to_string(bitsPerPixel)
        + (compressed ? "c" : "u");
}

/* GPU + driver + clip profile; every part sanitized, an empty part "unknown". */
inline std::string profileKey(const std::string & glRenderer, const std::string & driver, int width, int height,
                              int bitsPerPixel, bool compressed)
{
    return keyPart(glRenderer) + ";" + keyPart(driver) + ";"
        + GpuFieldTelemetryCore::sanitize(clipProfile(width, height, bitsPerPixel, compressed), 64);
}

/* PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r19 (sol r18 B1): the key a startup-probe loss is stored and counted on. Every build
 * before r19 stored such a loss on blankProfileKey(), and the builds before r17 (sol r14 B1, which charged it to nothing) also
 * stored an ordinary loss whose capture read no GL identity and no clip there, so a row on that key proves no startup-probe loss
 * (adversary 70a02243:A3: the claim is about those older builds, not r17 and r18). This key is one no build before r19 wrote,
 * and no profileKey can form: sanitize turns every '/' into '|'. The stored form is unchanged ("utcMs|key", parse takes the key whole), so an older
 * build reads the row and keeps it; it never counts it as its own startup key. */
constexpr const char * kStartupLossKey = "startup/unknown;unknown;unknown";

/* The key of a capture with no GL identity and no clip: "unknown;unknown;unknown". */
inline std::string blankProfileKey()
{
    return profileKey("", "", 0, 0, 0, false);
}

/* r19 (sol r18 B1): the key a handled loss books: kStartupLossKey for a startup-probe loss, else its profile key, or "" (books
 * none) when that is blankProfileKey(): a loss with nothing known about it is no repeat of anything (r11, r17). */
inline std::string handledLossKey(bool startupProbeLoss, const std::string & glRenderer, const std::string & driver, int width,
                                  int height, int bitsPerPixel, bool compressed)
{
    if (startupProbeLoss) return kStartupLossKey;
    const std::string key = profileKey(glRenderer, driver, width, height, bitsPerPixel, compressed);
    return key == blankProfileKey() ? std::string() : key;
}

struct Loss
{
    long long utcMs = 0;
    std::string key;
};

struct RecordResult
{
    int sameProfileInWindow = 0; /* including the loss just recorded; clamped to INT_MAX */
    bool setSafeStart = false;
};

/* later - earlier <= kWindowMs for later >= earlier, with no signed overflow whatever the stored values (adversary
 * 4ba63ef8:A3): the difference of two long longs, the later first, always fits an unsigned long long. */
constexpr bool withinWindowAfter(long long later, long long earlier)
{
    return static_cast<unsigned long long>(later) - static_cast<unsigned long long>(earlier)
        <= static_cast<unsigned long long>(kWindowMs);
}

/* The time a loss counts at: its fault time when that is within kWindowMs before the clock reading, else the reading. A fault
 * time from before the window (a wrong clock) would keep every stored entry in it, and one at or ahead of the reading is not a
 * time yet. The handler passes the reading it took BEFORE it read the store (PLAYBACK-BACKEND-R5-A1-CARRY-1 r2, adversary
 * 99c885e3:A1): a slow store read must not push a fault out of its window. No signed overflow at any value (99c885e3:A7):
 * faultUtcMs < clockMs comes first, so withinWindowAfter gets its later value first. */
constexpr long long lossTimeFor(long long faultUtcMs, long long clockMs)
{
    return faultUtcMs < clockMs && withinWindowAfter(clockMs, faultUtcMs) ? faultUtcMs : clockMs;
}

/* Drops entries older than kWindowMs before `loss` and every entry later than the present, the later of nowMs and
 * loss.utcMs (PLAYBACK-BACKEND-R5-A1-CARRY-1). An entry stamped after the present (a clock step back, a restored or
 * hand-edited store) is dropped, never clamped or kept-but-uncounted: kept, it would count once real time passed it.
 * Then appends `loss`. Counts the entries on the loss's profile within kWindowMs of it on either side: an entry up to the
 * present but more than kWindowMs after a loss handled late (adversary 37b4ee7a:A5) is no repeat of it, yet it is a real loss
 * and stays for the next one (adversary 4ba63ef8:A2). The count comes before the kMaxRecent cap (r2, adversary 30ef1b44:A1 =
 * 99c885e3:A3: counted after it, an in-window repeat the cap evicted was missed). The cap is the base's, by stored position: the
 * first stored entries go and the new loss, appended last, always stays (r3, adversary 27c55f81:A2: a cap by time could evict a
 * real loss a later repeat would count, where the base kept it). `recent` changes only in the final swap, after every read of
 * `loss`, so `loss` may be a row of `recent` (r4, sol r3c B1 class sweep). */
inline RecordResult recordLoss(std::vector<Loss> & recent, const Loss & loss, long long nowMs)
{
    const long long present = nowMs > loss.utcMs ? nowMs : loss.utcMs;
    std::vector<Loss> kept;
    for (const Loss & e : recent)
        if (e.utcMs <= present && (e.utcMs >= loss.utcMs || withinWindowAfter(loss.utcMs, e.utcMs))) kept.push_back(e);
    kept.push_back(loss);
    RecordResult r;
    // r4 (sol r3c H3): counted in a size_t and clamped, so a direct caller's oversized history cannot overflow the count.
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r19 (sol r18 B1): a row on blankProfileKey() proves no earlier loss on any profile
    // (a build before r19 stored an ordinary blank-capture loss there, and its startup-probe losses), so it is never a repeat: a
    // loss on that key counts itself alone. The row is kept as it was; only the count skips it.
    std::size_t same = 1;   // the loss just recorded (kept's last entry)
    const bool countsRepeats = loss.key != blankProfileKey();
    for (std::size_t i = 0; countsRepeats && i + 1 < kept.size(); ++i)
    {
        const Loss & e = kept[i];
        if (e.key == loss.key && (e.utcMs <= loss.utcMs || withinWindowAfter(e.utcMs, loss.utcMs))) ++same;
    }
    r.sameProfileInWindow = static_cast<int>(std::min<std::size_t>(same, static_cast<std::size_t>(INT_MAX)));
    r.setSafeStart = same >= static_cast<std::size_t>(kThreshold);
    if (kept.size() > kMaxRecent) kept.erase(kept.begin(), kept.end() - static_cast<std::ptrdiff_t>(kMaxRecent));
    recent.swap(kept);
    return r;
}

/* The session-loss handler's form (PLAYBACK-BACKEND-R5-A1-CARRY-1 r2, adversary d6aac082:A1): every stored entry later than
 * nowMs, the clock reading taken after the store, is dropped whatever the loss's own time, then recordLoss. The loss's time was
 * checked against an earlier reading, so after a clock step back it can be later than nowMs; it must not lift the bound to
 * itself and keep a stored entry ahead of the clock. The loss keeps its time (as the base stamped it). The drop is in place
 * (adversary 30ef1b44:A2): no stored entry is copied before recordLoss prunes it. The loss is COPIED before the drop (r4, sol r3c
 * B1), so a loss that is a row of `recent` is recorded as that row was, never as the row remove_if moved into its slot or as an
 * erased one. It is taken by const reference and copied in the body, not by value (adversary d0b15269:A4): a by-value parameter
 * is move-constructed from `std::move(recent[i])`, which empties the row that stays in the history. */
inline RecordResult recordHandledLoss(std::vector<Loss> & recent, const Loss & loss, long long nowMs)
{
    const Loss supplied = loss;
    recent.erase(std::remove_if(recent.begin(), recent.end(), [nowMs](const Loss & e) { return e.utcMs > nowMs; }),
                 recent.end());
    return recordLoss(recent, supplied, nowMs);
}

/* The present is the loss's own time: drops entries older than kWindowMs before `loss` or later than it. */
inline RecordResult recordLoss(std::vector<Loss> & recent, const Loss & loss)
{
    return recordLoss(recent, loss, loss.utcMs);
}

/* "utcMs|key" (the key may itself hold '|': only the first one separates). */
inline std::string serialize(const Loss & loss)
{
    return std::to_string(loss.utcMs) + "|" + loss.key;
}

inline bool parse(const std::string & text, Loss * out)
{
    const std::size_t bar = text.find('|');
    if (bar == std::string::npos || bar == 0 || bar + 1 >= text.size()) return false;
    long long ms = 0;
    for (std::size_t i = 0; i < bar; ++i)
    {
        if (text[i] < '0' || text[i] > '9' || i >= 18) return false;
        ms = ms * 10 + (text[i] - '0');
    }
    if (out)
    {
        out->utcMs = ms;
        out->key = text.substr(bar + 1);
    }
    return true;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r5 (key3 B1 and B2 on 612be3b6): which GPU and driver a safe start belongs to. */
struct GpuIdentity
{
    std::string renderer;
    std::string driver;
};

/* PLAYBACK-BACKEND-SETTING-UI-1 r20 (adversary a3ad0e1d:A7): one card read. `complete` is true only when the read reached the
 * end of the machine's adapter list and read at least one hardware adapter: such a read without the stored card proves the card
 * is gone, even when it holds no NVIDIA card at all. A read that failed, stopped early or saw only software adapters (a remote
 * session) is not complete, and its empty list is unknown. */
struct CardRead
{
    std::vector<GpuIdentity> cards;
    bool complete = false;
};

/* r6 adversary A1 (7379e8d6): a code point that prints nothing is a space in a card name: a C0 or C1 control, a Unicode
 * space, line or paragraph separator (Zs, Zl, Zp) and every format character (Cf: a soft hyphen, a zero-width space, a
 * byte-order mark, a bidi mark). The settings store hands the name back as UTF-8, so U+0085 arrives as C2 85. */
inline bool isBlankCodePoint(unsigned int cp)
{
    return cp <= 0x20 || (cp >= 0x7f && cp <= 0xa0) || cp == 0xad || (cp >= 0x600 && cp <= 0x605) || cp == 0x61c
        || cp == 0x6dd || cp == 0x70f || cp == 0x890 || cp == 0x891 || cp == 0x8e2 || cp == 0x1680 || cp == 0x180e
        || (cp >= 0x2000 && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202f) || (cp >= 0x205f && cp <= 0x206f)
        || cp == 0x3000 || cp == 0xfeff || (cp >= 0xfff9 && cp <= 0xfffb) || cp == 0x110bd || cp == 0x110cd
        || (cp >= 0x13430 && cp <= 0x1343f) || (cp >= 0x1bca0 && cp <= 0x1bca3) || (cp >= 0x1d173 && cp <= 0x1d17a)
        || cp == 0xe0001 || (cp >= 0xe0020 && cp <= 0xe007f);
}

/* The UTF-8 code point at text[i] and, in *len, its byte count. A byte that does not start a well-formed sequence (a
 * stray continuation byte, an overlong form, a surrogate, past U+10FFFF, a cut-off tail) is one byte, kNotUtf8. */
constexpr unsigned int kNotUtf8 = 0xffffffffu;
inline unsigned int nextCodePoint(const std::string & text, std::size_t i, std::size_t * len)
{
    const unsigned char b = static_cast<unsigned char>(text[i]);
    *len = 1;
    if (b < 0x80) return b;
    const std::size_t n = (b >= 0xc2 && b <= 0xdf) ? 2 : (b >= 0xe0 && b <= 0xef) ? 3 : (b >= 0xf0 && b <= 0xf4) ? 4 : 0;
    if (n == 0 || i + n > text.size()) return kNotUtf8;
    unsigned int cp = n == 2 ? (b & 0x1fu) : n == 3 ? (b & 0x0fu) : (b & 0x07u);
    for (std::size_t k = 1; k < n; ++k)
    {
        const unsigned char c = static_cast<unsigned char>(text[i + k]);
        if ((c & 0xc0) != 0x80) return kNotUtf8;
        cp = (cp << 6) | (c & 0x3fu);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10ffff)) || (cp >= 0xd800 && cp <= 0xdfff)) return kNotUtf8;
    *len = n;
    return cp;
}

/* A card name comparable across its two sources. GL_RENDERER ends in "/PCIe/SSE2" (stored sanitized, so "|PCIe|SSE2"),
 * the display adapter's name does not, and either may leave out the "NVIDIA " prefix. Every run of blank code points
 * (isBlankCodePoint) and bytes that are not UTF-8 is one space (a hand-edited store). */
inline std::string rendererKey(const std::string & renderer)
{
    std::string out;
    for (std::size_t i = 0; i < renderer.size();)
    {
        const char c = renderer[i];
        if (c == '|' || c == '/') break;
        std::size_t len = 1;
        const unsigned int cp = nextCodePoint(renderer, i, &len);
        if (cp == kNotUtf8 || isBlankCodePoint(cp))
        {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        }
        else if (len == 1)
            out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
        else
            out.append(renderer, i, len);
        i += len;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    const std::string prefix = "nvidia ";
    if (out.compare(0, prefix.size(), prefix) == 0) out.erase(0, prefix.size());
    return out;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 383db220:A3): C's NaN with a payload, "nan(n-char-sequence)" as strtod reads it
 * ("NaN(payload)", "-nan(0x7ff8_1)"), in a key, so lower case: an optional sign, "nan(", letters, digits and underscores, ")".
 * Returns the index just past it when one starts at start and ends by end, else std::string::npos. closeOptional: the ")" may be
 * missing when the text runs out right there (namesACard trims a closing bracket off a word's edge before it reads it). */
inline std::size_t nanWithPayloadEnd(const std::string & key, std::size_t start, std::size_t end, bool closeOptional)
{
    std::size_t i = start;
    if (i < end && (key[i] == '+' || key[i] == '-')) ++i;
    if (end - i < 4 || key.compare(i, 4, "nan(") != 0) return std::string::npos;
    for (i += 4; i < end && ((key[i] >= 'a' && key[i] <= 'z') || (key[i] >= '0' && key[i] <= '9') || key[i] == '_'); ++i) {}
    if (i < end && key[i] == ')') return i + 1;
    return (closeOptional && i == end) ? i : std::string::npos;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 6a14e44d:A8): a special value as the legacy msvcrt printf writes it ("1.#QNAN",
 * "1.#QNAN0", "1.#INF00", "-1.#IND", "1.#QNAN0e+000", "1.#QO"), in a key, so lower case: an optional sign, digits, an optional
 * point and digits, "#", one to four letters, digits, an optional exponent. Returns the index just past it when one starts at
 * start (and is not followed by a letter or digit within end), else std::string::npos. */
inline std::size_t msvcrtSpecialEnd(const std::string & key, std::size_t start, std::size_t end)
{
    std::size_t i = start;
    const auto digit = [&key](std::size_t k) { return key[k] >= '0' && key[k] <= '9'; };
    if (i < end && (key[i] == '+' || key[i] == '-')) ++i;
    const std::size_t first = i;
    while (i < end && digit(i)) ++i;
    if (i == first) return std::string::npos;
    if (i < end && key[i] == '.')
        for (++i; i < end && digit(i); ++i) {}
    if (i >= end || key[i] != '#') return std::string::npos;
    ++i;
    // qnan / snan / inf / ind, or what msvcrt's rounding of that text prints at a small precision ("1.#QO", "1.#J", "-1.#IO",
    // "1.#R"): one to four letters (the msvcrt.dll sprintf oracle in the r18 run dir's a8_harness.cpp printed each of them)
    // PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 4dd9315f:A3): the exponent mark is a letter too, so "1.#qnane+000" is the
    // word "qnan" and the exponent "e+000", not the five letters "qnane". Each word length of one to four letters is tried,
    // and the longest text the rest of the grammar (digits, an optional exponent, then no letter or digit) completes is the
    // answer: "1#qe+000" is the word "q" and the exponent "e+000", not the word "qe" with "+000" left over.
    std::size_t letters = 0, best = std::string::npos;
    while (i + letters < end && key[i + letters] >= 'a' && key[i + letters] <= 'z') ++letters;
    for (std::size_t word = 1; word <= letters && word <= 4; ++word)
    {
        std::size_t k = i + word;
        while (k < end && digit(k)) ++k;
        if (k < end && key[k] == 'e')
        {
            std::size_t e = k + 1;
            if (e < end && (key[e] == '+' || key[e] == '-')) ++e;
            const std::size_t expFirst = e;
            while (e < end && digit(e)) ++e;
            if (e > expFirst) k = e;
        }
        if (k < end && ((key[k] >= 'a' && key[k] <= 'z') || digit(k))) continue;
        if (best == std::string::npos || k > best) best = k;
    }
    return best;
}

/* A word as a number prints: QVariant and QString::number give "1", "-2.5", "1e+03", "inf" and "nan". In a key, so lower
 * case. */
inline bool isNumberWord(const std::string & key, std::size_t start, std::size_t end)
{
    // r18 (adversary 383db220:A3): "nan(payload)" too, which UCRT strtod reads whole
    if (nanWithPayloadEnd(key, start, end, true) == end) return true;
    // r18 (adversary 6a14e44d:A8): and the legacy msvcrt spellings ("1.#QNAN", "-1.#IND00")
    if (msvcrtSpecialEnd(key, start, end) == end) return true;
    std::size_t i = start;
    if (i < end && (key[i] == '+' || key[i] == '-')) ++i;
    // r17 (adversary 43ca31af:A3): "Infinity" too, as .NET, JavaScript and strtod spell it
    if (key.compare(i, end - i, "inf") == 0 || key.compare(i, end - i, "nan") == 0 || key.compare(i, end - i, "infinity") == 0)
        return true;
    std::size_t digits = 0;
    while (i < end && key[i] >= '0' && key[i] <= '9') ++i, ++digits;
    if (i < end && key[i] == '.')
        for (++i; i < end && key[i] >= '0' && key[i] <= '9'; ++i) ++digits;
    if (digits == 0) return false;
    if (i < end && key[i] == 'e')
    {
        ++i;
        if (i < end && (key[i] == '+' || key[i] == '-')) ++i;
        std::size_t exponent = 0;
        while (i < end && key[i] >= '0' && key[i] <= '9') ++i, ++exponent;
        if (exponent == 0) return false;
    }
    return i == end;
}

/* PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary f117acbd:A6): a C99 hex float or hex integer as printf %a prints it ("0x1p+3",
 * "-0x1.8p-2", "0x1f"), in a key, so lower case. */
inline bool isHexNumberWord(const std::string & key, std::size_t start, std::size_t end)
{
    std::size_t i = start;
    if (i < end && (key[i] == '+' || key[i] == '-')) ++i;
    if (end - i < 2 || key[i] != '0' || key[i + 1] != 'x') return false;
    i += 2;
    const auto hex = [&key](std::size_t k) { return (key[k] >= '0' && key[k] <= '9') || (key[k] >= 'a' && key[k] <= 'f'); };
    std::size_t digits = 0;
    while (i < end && hex(i)) ++i, ++digits;
    if (i < end && key[i] == '.')
        for (++i; i < end && hex(i); ++i) ++digits;
    if (digits == 0) return false;
    if (i < end && key[i] == 'p')
    {
        ++i;
        if (i < end && (key[i] == '+' || key[i] == '-')) ++i;
        std::size_t exponent = 0;
        while (i < end && key[i] >= '0' && key[i] <= '9') ++i, ++exponent;
        if (exponent == 0) return false;
    }
    return i == end;
}

/* r17 (adversary f117acbd:A6): a number as any printer may write it, isNumberWord's forms or a hex float. The renderer
 * "1,234.5e-6." split into the runs "1", "234", "5e" and "6", and "5e" passed as a model word; "0x1p+3." gave "0x1p". Either one
 * cleared a stored safe start. namesACard reads a comma or an underscore as a separator, so "1,234.5e-6" is the two numbers
 * "1" and "234.5e-6", and "2000E,1234" keeps its model word. */
inline bool isPrintedNumber(const std::string & key, std::size_t start, std::size_t end)
{
    return isNumberWord(key, start, end) || isHexNumberWord(key, start, end);
}

/* Every NVIDIA card name holds a model word: a run of ASCII letters and digits with a letter in it that is not the vendor's
 * ("geforce", "rtx", "a10", "t4"). A key without one names no card, so the identity is unknown, never a change: only
 * punctuation or code points this rule does not know to be blank (r6 adversary A1), only a number ("3060", a QVariant 1,
 * "1e3", "nan") (r7b, adversary A3 on 5762235b; r8, e8b135b5:A1), or only the vendor's words and marks: "nvidia",
 * "corporation" and the "(R)" and "(TM)" of a trademark ("NVIDIA/PCIe/SSE2", "NVIDIA Corporation", "NVIDIA(R)"). The key is
 * rendererKey's: lower case, words split by one space. */
inline bool namesACard(const std::string & key)
{
    for (std::size_t start = 0; start < key.size();)
    {
        std::size_t end = key.find(' ', start);
        if (end == std::string::npos) end = key.size();
        // A number in brackets or quotes ("(1e+3)", "'1'") is still a number. PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28
        // A4 on 62bcf2f0): so is one that ends a sentence ("1e3.", "-2.5e-7."): a point at either edge is punctuation, and
        // trimming it keeps every number a number ("1." and ".5" read as 1 and 5).
        std::size_t first = start, last = end;
        const auto numberChar = [&key](std::size_t k) {
            return (key[k] >= 'a' && key[k] <= 'z') || (key[k] >= '0' && key[k] <= '9') || key[k] == '+' || key[k] == '-';
        };
        while (first < last && !numberChar(first)) ++first;
        while (last > first && !numberChar(last - 1)) --last;
        if (!isPrintedNumber(key, first, last))
        {
            // r17 (adversary f117acbd:A6): the word is read as tokens of the characters a printed number is made of (letters,
            // digits, point, sign); a token that is a printed number once its edge points are trimmed ("234.5e-6." of
            // "1,234.5e-6.", "0x1p+3") holds no model word. Any other token's runs are read as before.
            const auto tokenChar = [&key](std::size_t k) {
                return (key[k] >= 'a' && key[k] <= 'z') || (key[k] >= '0' && key[k] <= '9') || key[k] == '.' || key[k] == '+' ||
                       key[k] == '-';
            };
            for (std::size_t ts = start; ts < end;)
            {
                if (!tokenChar(ts))
                {
                    ++ts;
                    continue;
                }
                // r18 (adversary 383db220:A3): a NaN with its payload ("nan(pay_load)" of "nan(pay_load);5") is one number,
                // although its brackets and underscore are no token characters. r18 (a3ad0e1d:A5): read past the token's edge
                // points first, as the number rule trims them (".nan(payload);5" started on the point and kept "payload")
                std::size_t nanAt = ts;
                while (nanAt < end && key[nanAt] == '.') ++nanAt;
                const std::size_t nanEnd = nanWithPayloadEnd(key, nanAt, end, true);
                if (nanEnd != std::string::npos)
                {
                    ts = nanEnd;
                    continue;
                }
                // r18 (adversary 6a14e44d:A8): a legacy msvcrt special ("1.#qnan" of "1.#QNAN;5") is one number, although
                // its "#" is no token character
                const std::size_t specialEnd = msvcrtSpecialEnd(key, nanAt, end);
                if (specialEnd != std::string::npos)
                {
                    ts = specialEnd;
                    continue;
                }
                std::size_t te = ts;
                while (te < end && tokenChar(te)) ++te;
                std::size_t f = ts, l = te;
                while (f < l && !numberChar(f)) ++f;
                while (l > f && !numberChar(l - 1)) --l;
                if (f < l && isPrintedNumber(key, f, l))
                {
                    ts = te;
                    continue;
                }
                for (std::size_t i = ts; i < te;)
                {
                    const auto alnum = [&key](std::size_t k) { return (key[k] >= 'a' && key[k] <= 'z') || (key[k] >= '0' && key[k] <= '9'); };
                    if (!alnum(i))
                    {
                        ++i;
                        continue;
                    }
                    std::size_t runEnd = i;
                    bool letter = false;
                    for (; runEnd < te && alnum(runEnd); ++runEnd) letter = letter || key[runEnd] >= 'a';
                    const std::string run = key.substr(i, runEnd - i);
                    // r16 (pass 28 A4): a run that is itself a number as one prints ("1e3" of "1e3;5") is no model word either
                    // r18 (adversary a3ad0e1d:A6): "true" and "false" are a QVariant bool as text (a renderer stored as a
                    // Boolean), not a card's model word
                    if (letter && run != "nvidia" && run != "corporation" && run != "r" && run != "tm" && run != "true" &&
                        run != "false" && !isPrintedNumber(run, 0, run.size()))
                        return true;
                    i = runEnd;
                }
                ts = te;
            }
        }
        start = end + 1;
    }
    return false;
}

/* r8 (e8b135b5:A1): a name with any code point outside printable ASCII that prints something ("NVIDIA" and U+00AE, or U+034F,
 * a combining mark) is unknown, never a card: no NVIDIA card's name has one, and the rule cannot tell what such a name says.
 * A code point that prints nothing (isBlankCodePoint) and a byte that is not UTF-8 stay blanks, as in rendererKey. */
inline bool printableAsciiName(const std::string & renderer)
{
    for (std::size_t i = 0; i < renderer.size();)
    {
        std::size_t len = 1;
        const unsigned int cp = nextCodePoint(renderer, i, &len);
        if (cp != kNotUtf8 && !isBlankCodePoint(cp) && cp > 0x7e) return false;
        i += len;
    }
    return true;
}

/* An NVIDIA driver version: "610.74", "550.54.14". Not the GL version string another vendor's or a software renderer's
 * identity carries ("4.6.0 - Build 31.0.101.4502", "1.1.0"): such an identity says nothing about the CUDA card. */
inline bool isNvidiaDriver(const std::string & driver)
{
    std::size_t digits = 0;
    int groups = 0;
    std::size_t firstDigits = 0;
    for (std::size_t i = 0; i <= driver.size(); ++i)
    {
        const char c = i < driver.size() ? driver[i] : '.';
        if (c >= '0' && c <= '9')
        {
            ++digits;
            continue;
        }
        if (c != '.' || digits == 0) return false;
        if (groups == 0) firstDigits = digits;
        ++groups;
        digits = 0;
    }
    return groups >= 2 && firstDigits >= 3;
}

/* Windows reports NVIDIA's driver 610.74 as the display-driver version 32.0.16.1074: the last digit of the third part
 * and the four of the fourth. "" when that is no NVIDIA driver version. */
inline std::string nvidiaDriverFromWindowsVersion(unsigned int build, unsigned int revision)
{
    if (revision > 9999) return std::string();
    const unsigned int n = (build % 10) * 10000 + revision;
    const std::string minor = std::to_string(n % 100);
    const std::string driver = std::to_string(n / 100) + "." + (minor.size() < 2 ? "0" + minor : minor);
    return isNvidiaDriver(driver) ? driver : std::string();
}

/* Both halves known, and an NVIDIA card's. Anything else is UNKNOWN: never the same and never a change. */
inline bool identityKnown(const GpuIdentity & id)
{
    return printableAsciiName(id.renderer) && namesACard(rendererKey(id.renderer)) && isNvidiaDriver(id.driver);
}

enum class IdentityVerdict
{
    Keep,    /* same card and driver, or nothing known about the current ones */
    Record,  /* the stored identity is unknown: store `record`, keep the flag */
    Changed  /* a known identity differs from the known stored one: the flag clears */
};

struct IdentityCheck
{
    IdentityVerdict verdict = IdentityVerdict::Keep;
    GpuIdentity record;
};

/* The stored identity against what this process could read: `cards`, the machine's NVIDIA cards (GpuCardIdentity: all of
 * them, or empty when the read failed), and `gl`, the GL surface's one card. The flag clears when the card it was set on
 * has another driver (either source may show that, and it outranks a read of it at the stored driver: the card read is
 * taken once at startup, GL later, so the two disagree only when the driver changed in between; r7b, adversary A2 on
 * 5762235b), or when a card read that worked does not hold it. A card that is still there with the same driver keeps it,
 * whatever else is in the machine. r7 (r6 pass-3 A1 on f2de3792): GL names one card of maybe several, so it never shows
 * that the stored card is gone; with an empty card read that is unknown.
 * r20 (adversary a3ad0e1d:A7): `cardsComplete` is CardRead::complete. A complete read proves the stored card gone even when
 * it holds no NVIDIA card; without it, only a read that found a card shows that.
 * r20 (adversary aa73021f:A6): an unknown stored identity is filled in only from one card. A card read that holds two cards
 * cannot say which one the loss was on (CUDA picks its device 0, in its own order), so nothing is recorded and the flag stays;
 * a later read that holds one card records it. */
inline IdentityCheck checkIdentity(const GpuIdentity & stored, const std::vector<GpuIdentity> & cards, bool cardsComplete,
                                   const GpuIdentity & gl)
{
    IdentityCheck check;
    std::vector<GpuIdentity> known;
    for (const GpuIdentity & id : cards)
        if (identityKnown(id)) known.push_back(id);
    const bool cardsRead = cardsComplete || !known.empty();
    const std::size_t cardCount = known.size();
    if (identityKnown(gl)) known.push_back(gl);
    if (!identityKnown(stored))
    {
        if (known.empty())
        {
            // r20 (a3ad0e1d:A7 sibling): every CUDA loss was on an NVIDIA card, so a complete read with none (and no GL card)
            // proves that card gone even when its identity was never known
            if (cardsComplete) check.verdict = IdentityVerdict::Changed;
            return check;
        }
        for (std::size_t i = 1; i < cardCount; ++i)
        {
            const bool sameCard = rendererKey(known[i].renderer) == rendererKey(known.front().renderer)
                && known[i].driver == known.front().driver;
            if (!sameCard) return check;   // two cards: which one is unknown
        }
        check.verdict = IdentityVerdict::Record;
        check.record = known.front();
        return check;
    }
    const std::string storedKey = rendererKey(stored.renderer);
    bool atStoredDriver = false;
    bool atAnotherDriver = false;
    for (const GpuIdentity & id : known)
    {
        if (rendererKey(id.renderer) != storedKey) continue;
        (id.driver == stored.driver ? atStoredDriver : atAnotherDriver) = true;
    }
    if (atAnotherDriver || (!atStoredDriver && cardsRead)) check.verdict = IdentityVerdict::Changed;
    return check;
}

/* A card list with no completion: only a list that holds a card counts as read (the r7 rule). */
inline IdentityCheck checkIdentity(const GpuIdentity & stored, const std::vector<GpuIdentity> & cards, const GpuIdentity & gl)
{
    return checkIdentity(stored, cards, false, gl);
}

/* One card read that found one card, against the stored identity. An unknown identity, on either side, is never a
 * change. */
inline bool identityChanged(const std::string & storedRenderer, const std::string & storedDriver,
                            const std::string & currentRenderer, const std::string & currentDriver)
{
    const GpuIdentity stored = {storedRenderer, storedDriver};
    const GpuIdentity current = {currentRenderer, currentDriver};
    return checkIdentity(stored, std::vector<GpuIdentity>(1, current), GpuIdentity()).verdict == IdentityVerdict::Changed;
}

} // namespace GpuDeviceLossBreakerCore

#endif // GPU_DEVICE_LOSS_BREAKER_CORE_H
