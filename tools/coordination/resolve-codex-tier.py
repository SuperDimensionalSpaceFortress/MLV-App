"""Resolve a Codex model TIER (e.g. 'sol'; also 'luna', 'astra' and the visual-judge 'terra') to the current highest-version slug.

LANE-MODEL-CURRENCY-1: the fleet lane table names a TIER, never a pinned model id, for
every codex-engine lane -- Codex has no floating alias the way the claude CLI's
'opus'/'sonnet'/'fable' do, so this script is the resolution step that keeps a codex
lane off a superseded model without anyone hand-editing a version string.

Reads ~/.codex/models_cache.json (overridable via --cache, for tests and for an
operator-forced cache location), finds every model slug whose form is
'gpt-<version>-<tier>' with <tier> matching EXACTLY (a whole-tier-name match: 'sol'
never matches 'solar'), and returns the one with the highest numeric <version>
('6' beats '5.6'). FAILS CLOSED (nonzero exit, one JSON object on stdout with
"ok": false and a typed "error") when the cache is missing, unreadable, malformed,
or has no match for the tier -- never guesses and never falls back to a stale slug.

MODEL-POSTURE-R16-1 (doctrine R16, "latest model of each family, at high effort"): a model is
a candidate only when its cache entry has visibility 'list' (the catalogue's own "offered to
users" flag; 'hide' entries such as gpt-reserve never qualify) AND its supported reasoning
levels include 'high' (every lane runs at high effort, so a model that cannot run at high is no
candidate). A cache whose `fetched_at` is older than MAX_CACHE_AGE_DAYS (7) is refused with the
typed error "cache-stale:..." -- a stale catalogue silently names a superseded model -- and one
with no parseable `fetched_at` is refused as "cache-malformed:...". The success object carries
`fetchedAt` so Invoke-Lane can record the catalogue's age in the receipt.

Usage: python resolve-codex-tier.py --tier sol [--cache PATH]
       python resolve-codex-tier.py --tiers sol,luna,astra [--cache PATH]   (one catalogue read for every tier)
"""
import argparse
import datetime
import json
import os
import re
import sys

# r3 (r2b pass 3 advisory A5): \Z, not $ -- '$' also matches before a final LF, so 'gpt-6.2-sol\n' was a
# candidate (and won) although both consumers refuse it.
SLUG_RE = re.compile(r"^gpt-(?P<version>[0-9]+(?:\.[0-9]+)*)-(?P<tier>[a-z0-9]+)\Z")
# LANE-MODEL-CURRENCY-SOL-6-2-1 r3 (r2b pass 3 A3): the ONE catalogue-stamp grammar, RFC 3339 as the
# Codex CLI writes it. Invoke-Lane.ps1 and Promote-CodexPin.ps1 re-check a success result's fetchedAt
# against the same pattern (CODEX_FETCHED_AT_PATTERN there), so a stamp the resolver answers ok for is
# always one both consumers accept, and a forged one ("yesterday") never is. Used with fullmatch only.
# r5 (r4 pass A4): every field is bounded -- month 01-12, day 01-31, hour 00-23, minute and second 00-59,
# offset 00:00-23:59 -- because fromisoformat NORMALIZES an offset minute of 60 ('+00:60' read as +01:00)
# instead of refusing it. The calendar (2026-02-30, year 0000) is beyond a pattern: fromisoformat refuses it
# here, and the consumers' Test-CodexFetchedAtStamp checks the day against its month.
FETCHED_AT_RE = re.compile(r"[0-9]{4}-(?:0[1-9]|1[0-2])-(?:0[1-9]|[12][0-9]|3[01])[Tt ](?:[01][0-9]|2[0-3]):[0-5][0-9]:[0-5][0-9](?:\.[0-9]{1,9})?(?:[Zz]|[+-](?:[01][0-9]|2[0-3]):[0-5][0-9])")

REQUIRED_VISIBILITY = "list"
REQUIRED_REASONING_LEVEL = "high"
MAX_CACHE_AGE_DAYS = 7
# A fetched_at in the future by more than this is a broken clock or a forged cache, not "fresh".
MAX_CLOCK_SKEW = datetime.timedelta(days=1)


def _parse_version(version_text):
    return tuple(int(part) for part in version_text.split("."))


def default_cache_path():
    return os.path.join(os.path.expanduser("~"), ".codex", "models_cache.json")


def _parse_fetched_at(value):
    """ISO-8601 text ('2026-10-12T19:15:51.951223400Z', nanosecond fraction) -> aware datetime, or None."""
    if not isinstance(value, str):
        return None
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r2b: json.load accepts a lone UTF-16 surrogate ("\ud800"), and
    # fromisoformat takes any one character as the date/time separator. Such a stamp is not text the
    # consumers can decode (System.Text.Json's GetString throws), so it is no parseable fetched_at.
    try:
        value.encode("utf-8")
    except UnicodeEncodeError:
        return None
    # r3: and fromisoformat accepts far more than RFC 3339 (any separator, '+0000', no seconds), which
    # the consumers cannot re-check; only the shared grammar is a catalogue stamp.
    if FETCHED_AT_RE.fullmatch(value) is None:
        return None
    text = value.strip()
    if text.endswith(("Z", "z")):
        text = text[:-1] + "+00:00"
    # datetime.fromisoformat accepts at most 6 fractional digits on the supported Pythons; the
    # Codex CLI writes 9. The extra digits are below the precision any age check needs.
    text = re.sub(r"(\.[0-9]{6})[0-9]+", r"\1", text)
    try:
        parsed = datetime.datetime.fromisoformat(text)
    except ValueError:
        return None
    if parsed.tzinfo is None:
        return None
    return parsed


def _supports_required_level(entry):
    levels = entry.get("supported_reasoning_levels")
    if not isinstance(levels, list):
        return False
    for level in levels:
        effort = level.get("effort") if isinstance(level, dict) else level
        if effort == REQUIRED_REASONING_LEVEL:
            return True
    return False


class _NonFiniteJsonNumber(ValueError):
    """r10 (r9 pass 4 A3): NaN, Infinity and -Infinity are not JSON (RFC 8259 section 6); json.load accepts them."""


def _refuse_non_finite(constant):
    raise _NonFiniteJsonNumber("non-finite JSON number %s" % constant)


def _finite_float(text):
    # r10 pass 5 A5: a JSON number past the double range ('1e400') decodes to infinity without parse_constant.
    value = float(text)
    if value != value or value in (float("inf"), float("-inf")):
        raise _NonFiniteJsonNumber("non-finite JSON number %s" % text)
    return value


class _RepeatedJsonMember(ValueError):
    """r10 pass 5 A6: a repeated member name lets a later value hide an earlier one of the wrong type."""


def _unique_members(pairs):
    seen = {}
    for key, value in pairs:
        if key in seen:
            raise _RepeatedJsonMember("repeated JSON member %r" % (key,))
        seen[key] = value
    return seen


def _load_catalogue(cache_path, now=None):
    """Read and check the catalogue ONCE -> (data, None), or (None, errorToken)."""
    if not os.path.isfile(cache_path):
        return None, "cache-not-found:%s" % cache_path
    try:
        with open(cache_path, "r", encoding="utf-8") as handle:
            # r10 (r9 pass 4 A3): parse_constant is called for exactly NaN, Infinity and -Infinity; each is refused,
            # so a cache carrying one is cache-unreadable (a miss), never a value normalized further down.
            # r10 pass 5: parse_float refuses a number that overflows to infinity, and object_pairs_hook refuses a
            # repeated member name in any object, so no decoded value hides or replaces what the file says.
            data = json.load(handle, parse_constant=_refuse_non_finite, parse_float=_finite_float,
                             object_pairs_hook=_unique_members)
    # r3 (r2b pass 3 advisory A6): a catalogue nested deeper than the decoder's stack is a RecursionError.
    # r5 pass 2 A11: and a plain ValueError -- an integer past the 4300-digit conversion limit is not a
    # JSONDecodeError, and it escaped with no JSON envelope at all.
    except (OSError, ValueError, UnicodeDecodeError, RecursionError) as exc:
        return None, "cache-unreadable:%s" % exc
    models = data.get("models") if isinstance(data, dict) else None
    if not isinstance(models, list):
        return None, "cache-malformed:no-models-list"
    # r10 (r9 pass 4 A3): every top-level field the loader reads has ONE JSON type. client_version is a JSON string,
    # null or absent; any other type (a number, a Boolean, an object, a list) refuses the whole cache instead of being
    # read as "unknown". fetched_at is a JSON string (checked by _parse_fetched_at below), models a JSON list (above).
    client_version = data.get("client_version")
    if client_version is not None and not isinstance(client_version, str):
        return None, "cache-malformed:client_version-not-a-string:%s" % type(client_version).__name__
    fetched_text = data.get("fetched_at")
    fetched = _parse_fetched_at(fetched_text)
    if fetched is None:
        return None, "cache-malformed:no-parseable-fetched_at:%r" % (fetched_text,)
    now = now or datetime.datetime.now(datetime.timezone.utc)
    age = now - fetched
    if age < -MAX_CLOCK_SKEW:
        return None, "cache-malformed:fetched_at-in-the-future:%s" % fetched_text
    if age > datetime.timedelta(days=MAX_CACHE_AGE_DAYS):
        return None, "cache-stale:fetched_at=%s age_days=%.1f max_days=%d" % (
            fetched_text, age.total_seconds() / 86400.0, MAX_CACHE_AGE_DAYS)
    return data, None


def _client_version(data):
    # client_version names the Codex CLI that wrote this cache. The file is shared by every CLI on
    # the machine (global and pinned), each rewriting it with the catalogue ITS version was offered,
    # so the receipt records it beside the model it chose.
    client_version = data.get("client_version")
    if not isinstance(client_version, str):
        return None
    # LANE-MODEL-CURRENCY-SOL-6-2-1 r5 (r4 pass A8): json.load accepts a lone UTF-16 surrogate ("\ud800"), which
    # both consumers' System.Text.Json GetString refuses, so the resolver's own success result was refused for an
    # informational field. Text that is not strict UTF-8 is no client version: it is reported as null.
    try:
        client_version.encode("utf-8")
    except UnicodeEncodeError:
        return None
    return client_version


def resolve_with_meta(tier, cache_path, now=None):
    """-> ({"model": slug, "fetchedAt": text, "clientVersion": text|None}, None) on success, or (None, errorToken)."""
    data, error = _load_catalogue(cache_path, now)
    if error:
        return None, error
    slug, error = _select_tier(tier, data["models"])
    if error:
        return None, error
    return {"model": slug, "fetchedAt": data["fetched_at"], "clientVersion": _client_version(data)}, None


def resolve_tiers(tiers, cache_path, now=None):
    """LANE-MODEL-CURRENCY-SOL-6-2-1 r2b: every tier from ONE read of the catalogue, so the models and
    the stamp a pin records always come from the same catalogue (the shared cache is rewritten by
    every codex CLI on the machine).
    -> ({"models": {tier: slug}, "fetchedAt": text, "clientVersion": text|None}, None, None) on success,
       or (None, tierOrNone, errorToken): tier is None when the catalogue itself was refused."""
    data, error = _load_catalogue(cache_path, now)
    if error:
        return None, None, error
    models = {}
    for tier in tiers:
        slug, error = _select_tier(tier, data["models"])
        if error:
            return None, tier, error
        models[tier] = slug
    return {"models": models, "fetchedAt": data["fetched_at"], "clientVersion": _client_version(data)}, None, None


def _select_tier(tier, models):
    """-> (slug, None) for the highest-version listed/high model of this tier, or (None, errorToken)."""
    candidates = []
    for entry in models:
        slug = entry.get("slug") if isinstance(entry, dict) else None
        if not isinstance(slug, str):
            continue
        match = SLUG_RE.match(slug)
        if not match or match.group("tier") != tier:
            continue
        # MODEL-POSTURE-R16-1: only models the catalogue lists AND that can run at high effort.
        if entry.get("visibility") != REQUIRED_VISIBILITY or not _supports_required_level(entry):
            continue
        # CODEX-OVERSIZED-VERSION-TOKEN-1 (sol hardening): SLUG_RE has no length limit on the
        # version digits, but CPython's int() conversion refuses a decimal string beyond its
        # configured digit limit (ValueError, default ~4300 digits) as a DoS guard. A cache
        # entry with a version token that long is semantically malformed either way, so it is
        # skipped as a non-candidate -- the same treatment as a slug that fails SLUG_RE entirely
        # -- rather than raising past resolve()'s callers and breaking the one-JSON-object
        # failure contract every other malformed-cache path here already keeps.
        try:
            version = _parse_version(match.group("version"))
        except ValueError:
            continue
        candidates.append((version, slug))
    if not candidates:
        return None, "no-tier-match:%s" % tier
    candidates.sort(key=lambda pair: pair[0])
    return candidates[-1][1], None


def resolve(tier, cache_path, now=None):
    """-> (resolvedModel, None) on success, or (None, errorToken) on any failure."""
    meta, error = resolve_with_meta(tier, cache_path, now)
    if error:
        return None, error
    return meta["model"], None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    which = parser.add_mutually_exclusive_group(required=True)
    which.add_argument("--tier")
    # r2b: comma-separated tiers, all resolved from one read of the catalogue (Promote-CodexPin.ps1).
    which.add_argument("--tiers")
    parser.add_argument("--cache", default=default_cache_path())
    args = parser.parse_args(argv)

    if args.tiers is not None:
        tiers = [t.strip() for t in args.tiers.split(",") if t.strip()]
        if not tiers:
            print(json.dumps({"ok": False, "tier": None, "cache": args.cache, "error": "no-tiers"}))
            return 1
        multi, tier, error = resolve_tiers(tiers, args.cache)
        if error:
            print(json.dumps({"ok": False, "tier": tier, "cache": args.cache, "error": error}))
            return 1
        print(json.dumps({"ok": True, "tiers": [{"tier": t, "resolvedModel": multi["models"][t]} for t in tiers],
                          "fetchedAt": multi["fetchedAt"], "clientVersion": multi["clientVersion"]}))
        return 0

    meta, error = resolve_with_meta(args.tier, args.cache)
    if error:
        print(json.dumps({"ok": False, "tier": args.tier, "cache": args.cache, "error": error}))
        return 1
    print(json.dumps({"ok": True, "tier": args.tier, "resolvedModel": meta["model"],
                      "fetchedAt": meta["fetchedAt"], "clientVersion": meta["clientVersion"]}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
