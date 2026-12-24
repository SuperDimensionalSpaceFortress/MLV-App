"""Train a local recovery model. Reads DNG Auto Processor's teaching store, never footage."""
import argparse
import json
import math
import statistics as stats
from collections import defaultdict
from pathlib import Path


def load_training_json(text):
    # A duplicate alias or ignored flag could move a held-out project into training.
    def unique(pairs):
        record = {}
        for key, value in pairs:
            if key in record:
                raise ValueError("duplicate training field")
            record[key] = value
        return record

    def reject_constant(token):
        raise ValueError(f"invalid JSON number {token}")

    return json.loads(text, object_pairs_hook=unique, parse_constant=reject_constant)


def features(row):
    values = [row.get(k) for k in ("gw_r", "gw_b", "wp_r", "wp_b")]
    if not all(type(x) in (int, float) and 0 < x < 8 for x in values):
        return None
    ratios = (values[0] / values[1], values[2] / values[3])
    if not all(math.isfinite(r) and r > 0 for r in ratios):
        return None
    return tuple(map(math.log, ratios))


def fit(rows, target_shoots):
    if len(target_shoots) < 3:
        raise ValueError("too few projects")
    # Only shoots contributing usable white balance features can qualify
    # this fit. Delivered images vote on warmth independently.
    if len({shoot for shoot, x, _ in rows if x is not None}) < 3:
        raise ValueError("too few projects")
    # Two-feature ridge in standard deviation units, with an unpenalized intercept.
    samples = [(x, t) for _, x, t in rows if x is not None]
    if len(samples) < 30:
        raise ValueError("too few indoor illuminants")
    means = [stats.mean(x[i] for x, _ in samples) for i in range(2)]
    scales = [stats.pstdev(x[i] for x, _ in samples) for i in range(2)]
    if min(scales) < 1.e-5:
        raise ValueError("degenerate illuminants")
    mean_t = stats.mean(t for _, t in samples)
    xx = yy = 10.0
    xy = xt = yt = 0.0
    for x, t in samples:
        a, b = [(x[i] - means[i]) / scales[i] for i in range(2)]
        xx += a * a
        yy += b * b
        xy += a * b
        xt += a * (t - mean_t)
        yt += b * (t - mean_t)
    det = xx * yy - xy * xy
    slopes = [(xt * yy - yt * xy) / det, (yt * xx - xt * xy) / det]
    # Match RecoveryModel::parse for both held-out and published models.
    indoor_k = stats.median(t for _, _, t in rows)
    if not (2500 <= indoor_k <= 7500 and 2000 <= mean_t <= 10000
            and all(abs(x) < 2 for x in means)
            and all(1e-5 < x < 2 for x in scales)
            and all(abs(x) < 5000 for x in slopes)):
        raise ValueError("recovery model outside runtime limits")
    return dict(mean=means, scale=scales, slope=slopes, intercept=mean_t,
                indoorK=indoor_k, illuminants=len(samples))


def recovery_kelvin(value):
    # The mixed-light probe starts at 6000 K. Match qRound and the 2000 K cap.
    return max(4000, min(6000, math.floor(value + 0.5)))


def predict(model, x):
    if x is not None:
        a, b = [(x[i] - model["mean"][i]) / model["scale"][i] for i in range(2)]
        if max(abs(a), abs(b)) <= 3:
            return recovery_kelvin(model["intercept"] + model["slope"][0]*a + model["slope"][1]*b)
    return recovery_kelvin(model["indoorK"])


def train(db, outputs, excluded, aliases=None):
    # Resolve every mirror chain before eligibility, grouping or fold assignment.
    def valid_id(value):
        return isinstance(value, str) and bool(value.strip())

    if not isinstance(outputs, list):
        raise ValueError("expected a list of delivered targets")
    mapping = {} if aliases is None else aliases
    if not isinstance(mapping, dict) or any(not valid_id(key) or not valid_id(value)
                                            for key, value in mapping.items()):
        raise ValueError("expected project aliases mapping nonempty IDs to shoot IDs")
    aliases = {}
    for name in mapping:
        project = name
        seen = set()
        while project in mapping:
            if project in seen:
                raise ValueError("cyclic project aliases")
            seen.add(project)
            project = mapping[project]
        aliases[name] = project
    projects = db.get("projects")
    if not isinstance(projects, dict) or any(
            not valid_id(key) or not isinstance(info, dict) or type(info.get("ignored", False)) is not bool
            for key, info in projects.items()):
        raise ValueError("expected project records with boolean ignored flags")
    blocked = set(excluded) | {key for key, info in projects.items() if info.get("ignored")}
    blocked = {aliases.get(key, key) for key in blocked}
    if db.get("schema") != "look-teaching-store.v1":
        raise ValueError("unsupported teaching store")
    groups = defaultdict(dict)
    indoor_by_clip = {}
    registered = set()

    def eligible(project):
        return aliases.get(project, project) not in blocked

    def target(project, clip, ratio):
        if type(ratio) in (int, float) and 0.2 < ratio < 8:
            groups[aliases.get(project, project)][clip] = ratio

    # Originals go first so only a missing clip can be supplied by mirrors.
    def source_order(item):
        key, row = item
        project = row["projectId"]
        return (aliases.get(project, project) != project, key)

    def stored_target(row):
        output = row.get("outputTarget")
        if output is None:
            return None
        if not isinstance(output, dict):
            raise ValueError("expected outputTarget to be an object or null")
        return output.get("rbRatio")

    def measurements(row):
        # Compare the fields used for selection and fitting. Keep booleans
        # distinct from numbers, as in features() and target().
        values = (row["env"], row["look"].get("Temperature"),
                  stored_target(row),
                  *(row.get(k) for k in ("gw_r", "gw_b", "wp_r", "wp_b")))
        return tuple((isinstance(v, bool), v) for v in values)

    # Resolve ownership before filtering. A rejected original must not
    # silently re-enable an older mirror's indoor label or target.
    canonical = {}
    for key, row in sorted(db["clips"].items(), key=source_order):
        project = row["projectId"]
        if project not in db["projects"] or not eligible(project):
            continue
        registered.add(project)
        shoot = aliases.get(project, project)
        prefix = project + "__"
        if not valid_id(key) or not key.startswith(prefix) or not valid_id(key[len(prefix):]):
            raise ValueError("clip key must begin with its project ID and contain a clip ID")
        clip = key[len(prefix):].casefold()
        prior = canonical.get((shoot, clip))
        if prior is not None:
            if prior["projectId"] == shoot and project != shoot:
                continue
            if measurements(prior) != measurements(row):
                raise ValueError("conflicting training measurements for a canonical clip")
            continue
        canonical[shoot, clip] = row
    for (shoot, clip), row in sorted(canonical.items()):
        project = row["projectId"]
        temperature = row["look"].get("Temperature")
        if row["env"] == "Indoor" and type(temperature) in (int, float) and 2000 <= temperature <= 10000:
            indoor_by_clip[shoot, clip] = (shoot, features(row), temperature)
        target(project, clip, stored_target(row))
    # The caller maps duplicate exports to a common project/clip. A delivered
    # sequence supersedes an XMP approximation. Never infer temperature from a JPEG.
    delivered = {}
    for row in outputs:
        if (not isinstance(row, (list, tuple)) or len(row) != 3
                or not valid_id(row[0]) or not valid_id(row[1])
                or not isinstance(row[2], (int, float)) or not math.isfinite(row[2])):
            raise ValueError("expected delivered [project ID, clip ID, finite ratio]")
        project, clip, ratio = row
        if not eligible(project) or type(ratio) is bool or not 0.2 < ratio < 8:
            continue
        key = aliases.get(project, project), clip.casefold()
        if key in delivered and delivered[key] != ratio:
            raise ValueError("conflicting delivered ratios for a canonical clip")
        delivered[key] = ratio
        target(project, clip.casefold(), ratio)
    indoor = [indoor_by_clip[key] for key in sorted(indoor_by_clip)]
    model = fit(indoor, groups.keys())
    # Each shoot gets one vote even if one has hundreds of clips.
    upper = [stats.quantiles(values.values(), n=10, method="inclusive")[8] if len(values) > 1
             else next(iter(values.values())) for values in groups.values()]
    ceiling = min(2.5, max(1.25, stats.mean(upper)))
    unavailable = 0
    errors = []
    for project in sorted({key for key, x, _ in indoor if x is not None}):
        try:
            fold = fit([row for row in indoor if row[0] != project], groups.keys() - {project})
        except ValueError:
            # With no loadable model both runtime paths retain the 6000 K input.
            unavailable += 1
            fold = None
        for group, x, t in indoor:
            if group == project and x:
                median = recovery_kelvin(fold["indoorK"]) if fold else 6000
                estimate = predict(fold, x) if fold else 6000
                errors.append((abs(median - t), abs(estimate - t)))
    baseline, ridge = [stats.mean(v) for v in zip(*errors)]
    model.update(schema=1, warmLimit=ceiling, useRidge=ridge < baseline,
                 projects=len(groups), targets=sum(map(len, groups.values())), indoor=len(indoor))
    return model, dict(registered=len(registered), projects=sorted(groups),
                       unavailableFolds=unavailable, validationN=len(errors), medianMAE=baseline, ridgeMAE=ridge)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("store", type=Path)
    parser.add_argument("--targets", type=Path, help="JSON array of [project ID, clip ID, rendered mean R/B]")
    parser.add_argument("--aliases", type=Path, help="JSON mapping of alternate project IDs to shoot IDs")
    parser.add_argument("--exclude", action="append", default=[])
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    aliases = load_training_json(args.aliases.read_text(encoding="utf-8-sig")) if args.aliases else {}
    if not isinstance(aliases, dict):
        parser.error("--aliases must be a JSON object")
    model, report = train(load_training_json(args.store.read_text(encoding="utf-8-sig")),
                          load_training_json(args.targets.read_text(encoding="utf-8-sig")) if args.targets else [],
                          set(args.exclude),
                          aliases)
    # One new file, never replace a previous generation or write the source store.
    with args.output.open("x", encoding="utf-8") as out:
        print(json.dumps(model, allow_nan=False, indent=2), file=out)
    print(json.dumps(report))
