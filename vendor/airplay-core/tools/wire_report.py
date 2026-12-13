#!/usr/bin/env python3
"""Read a wire trace (JSONL) and answer the questions it can answer.

Usage:
    python tools/wire_report.py trace.jsonl [--json] [--require METHOD PATH ...]

Exit code is 0 when the trace parses and every `--require` pair was exercised
with a status below 400, otherwise 1. The report names the registry entries the
run speaks to; it never claims that a field is correct just because a request
was answered.

Format: docs/WIRE-TRACE-FORMAT.md.
"""

import argparse
import json
import sys
from collections import Counter, OrderedDict, defaultdict

VERSION = 1

# Reference method lists recorded per receiver build (registry R-04). Used only
# to say which of them a run exercised, never to prove compatibility.
HOMEPOD_METHODS = [
    "ANNOUNCE", "SETUP", "RECORD", "PAUSE", "FLUSH", "TEARDOWN", "OPTIONS",
    "GET_PARAMETER", "SET_PARAMETER", "POST", "GET", "PUT",
]
LG_METHODS = [
    "ANNOUNCE", "SETUP", "RECORD", "PAUSE", "FLUSH", "FLUSHBUFFERED",
    "TEARDOWN", "OPTIONS", "POST", "GET", "PUT",
]

REQUIRED_KEYS = ["v", "seq", "ts", "up_ms", "src", "ev", "sess", "f"]


def load(path):
    events, invalid = [], []
    with open(path, "r", encoding="utf-8") as handle:
        for line_no, raw in enumerate(handle, 1):
            raw = raw.strip()
            if not raw:
                continue
            try:
                event = json.loads(raw)
            except json.JSONDecodeError as error:
                invalid.append((line_no, f"not json: {error}"))
                continue
            missing = [key for key in REQUIRED_KEYS if key not in event]
            if missing:
                invalid.append((line_no, f"missing {','.join(missing)}"))
                continue
            if event["v"] != VERSION:
                invalid.append((line_no, f"version {event['v']}"))
                continue
            events.append(event)
    return events, invalid


def bits(mask, index):
    return (mask >> index) & 1


def body_spec(fields):
    """Composition of a plist body from its `bk.*` fields, as recorded."""
    keys = OrderedDict()
    for key in sorted(fields):
        if key.startswith("bk."):
            keys[key[len("bk."):]] = fields[key]
    return keys


def analyse(events):
    out = OrderedDict()
    out["events"] = len(events)
    out["by_kind"] = dict(Counter(event["ev"] for event in events))

    requests = [e for e in events if e["ev"] == "rtsp.request"]
    responses = [e for e in events if e["ev"] == "rtsp.response"]
    calls = Counter()
    statuses = defaultdict(list)
    for response in responses:
        key = f"{response['f'].get('method')} {response['f'].get('path')}"
        calls[key] += 1
        statuses[key].append(response["f"].get("status"))
    out["calls"] = {key: {"count": count, "statuses": statuses[key]} for key, count in sorted(calls.items())}
    out["requests"] = len(requests)
    out["responses"] = len(responses)

    # Тела: состав plist-словаря (`bk.*`) или отпечаток для всего остального.
    # Одинаковые тела одного метода и пути считаются вместе.
    bodies = OrderedDict()
    for event in events:
        if event["ev"] not in ("rtsp.request", "rtsp.response"):
            continue
        fields = event["f"]
        if "body_len" not in fields:
            continue
        keys = body_spec(fields)
        if not keys and "body" not in fields:
            continue
        entry = OrderedDict()
        entry["kind"] = event["ev"].split(".", 1)[1]
        entry["method"] = fields.get("method")
        entry["path"] = fields.get("path")
        entry["len"] = fields.get("body_len")
        if keys:
            entry["keys"] = keys
        if "bk_skipped" in fields:
            entry["skipped"] = fields["bk_skipped"]
        if "body" in fields:
            entry["digest"] = fields["body"]
        signature = json.dumps(entry, ensure_ascii=False)
        if signature in bodies:
            bodies[signature]["count"] += 1
        else:
            entry["count"] = 1
            bodies[signature] = entry
    out["bodies"] = list(bodies.values())

    methods = sorted({e["f"].get("method") for e in requests if e["f"].get("method")})
    paths = sorted({e["f"].get("path") for e in requests if e["f"].get("path")})
    out["methods"] = methods
    out["paths"] = paths
    out["covered_homepod"] = [m for m in HOMEPOD_METHODS if m in methods]
    out["covered_lg"] = [m for m in LG_METHODS if m in methods]
    out["only_homepod"] = [m for m in HOMEPOD_METHODS if m not in LG_METHODS and m not in methods]
    out["only_lg"] = [m for m in LG_METHODS if m not in HOMEPOD_METHODS and m not in methods]

    cards = [e["f"] for e in events if e["ev"] == "info.card"]
    out["info_cards"] = cards
    if cards:
        card = cards[-1]
        try:
            mask = int(card.get("features", "0x0"), 16)
        except ValueError:
            mask = 0
        out["advertised_bits"] = {
            "bit15_progress": bits(mask, 15),
            "bit16_artwork": bits(mask, 16),
            "bit17_text": bits(mask, 17),
            "bit27_legacy_pairing": bits(mask, 27),
            "bits_ge_32": mask >> 32,
        }

    transitions = [
        f"{e['f'].get('from')}->{e['f'].get('to')}({e['f'].get('reason')})"
        for e in events
        if e["ev"] == "session.state"
    ]
    out["transitions"] = transitions
    out["pairing_complete"] = sum(1 for e in events if e["ev"] == "session.state"
                                  and e["f"].get("reason") == "pair.complete")

    anchors = [e["f"] for e in events if e["ev"] == "timing.anchor"]
    out["anchors"] = len(anchors)
    if anchors:
        out["anchor_rates"] = sorted({a.get("rate") for a in anchors})
        out["first_anchor"] = anchors[0]

    out["groups"] = [e["f"] for e in events if e["ev"] == "media.group"]
    out["windows"] = [
        {"component": e["f"].get("component"), "action": e["f"].get("action")}
        for e in events if e["src"] == "win"
    ]
    out["rejected"] = [
        {"method": e["f"].get("method"), "path": e["f"].get("path"), "status": e["f"].get("status")}
        for e in responses
        if (e["f"].get("status") or 0) >= 400
    ]
    return out


def emit_text(report, invalid, path):
    print(f"trace: {path}")
    print(f"events: {report['events']}, invalid lines: {len(invalid)}")
    if invalid:
        for line_no, why in invalid[:5]:
            print(f"  line {line_no}: {why}")
    print("\ncalls:")
    for key, info in report["calls"].items():
        print(f"  {str(info['statuses']):<14} {key}")
    if not report["calls"]:
        print("  (none)")
    print("\nbodies:")
    if not report["bodies"]:
        print("  (none)")
    for body in report["bodies"]:
        line = f"  {body['kind']:<8} {body['method']} {body['path']}  len={body['len']}"
        if body["count"] > 1:
            line += f"  x{body['count']}"
        print(line)
        if body.get("keys"):
            rendered = " ".join(f"{key}={value}" for key, value in body["keys"].items())
            print(f"    keys: {rendered}")
            if body.get("skipped"):
                print(f"    (+{body['skipped']} keys not recorded)")
        elif body.get("digest"):
            print(f"    digest: {body['digest']} (body is not a plist dictionary)")
    print("\nregistry:")
    print(f"  R-04 methods seen: {', '.join(report['methods']) or '-'}")
    print(f"       HomePod list covered: {', '.join(report['covered_homepod']) or '-'}")
    print(f"       LG list covered:      {', '.join(report['covered_lg']) or '-'}")
    if report["only_homepod"]:
        print(f"       not exercised (only in HomePod list): {', '.join(report['only_homepod'])}")
    if report["only_lg"]:
        print(f"       not exercised (only in LG list): {', '.join(report['only_lg'])}")
    for card in report["info_cards"]:
        print(f"  C-03/C-04 advertised features: {card.get('features')} "
              f"({card.get('features_txt')}), statusFlags={card.get('status_flags')}, "
              f"model={card.get('model')}, srcvers={card.get('srcvers')}")
    if "advertised_bits" in report:
        flags = report["advertised_bits"]
        print(f"       bits: 15={flags['bit15_progress']} 16={flags['bit16_artwork']} "
              f"17={flags['bit17_text']} 27={flags['bit27_legacy_pairing']} "
              f"high=0x{flags['bits_ge_32']:X}")
    print(f"  C-01 pairing: pair.complete x{report['pairing_complete']}")
    if report["transitions"]:
        print(f"       transitions: {' | '.join(report['transitions'])}")
    print(f"  R-08 anchors: {report['anchors']}"
          + (f", rates {report['anchor_rates']}" if report.get("anchor_rates") else ""))
    if report["groups"]:
        print(f"       group events: {report['groups']}")
    if report["windows"]:
        print(f"  win side: {report['windows']}")
    if report["rejected"]:
        print(f"  rejected: {report['rejected']}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument("--json", action="store_true", help="print the report as JSON")
    parser.add_argument("--require", nargs="+", action="append", metavar=("METHOD", "PATH"),
                        help="a call that must appear with a status below 400")
    args = parser.parse_args(argv)

    events, invalid = load(args.trace)
    report = analyse(events)
    if args.json:
        json.dump({"report": report, "invalid": invalid}, sys.stdout, ensure_ascii=False, indent=2)
        print()
    else:
        emit_text(report, invalid, args.trace)

    failures = []
    if invalid:
        failures.append(f"{len(invalid)} invalid lines")
    for pair in args.require or []:
        if len(pair) != 2:
            failures.append(f"--require needs METHOD and PATH, got {pair}")
            continue
        method, path = pair
        found = report["calls"].get(f"{method} {path}")
        if not found:
            failures.append(f"{method} {path} was not exercised")
        elif not any((status or 0) < 400 for status in found["statuses"]):
            failures.append(f"{method} {path} returned {found['statuses']}")
    if failures:
        print("\nFAIL:", "; ".join(failures), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
