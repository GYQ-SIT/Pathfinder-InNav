#!/usr/bin/env python3
"""Render an actual intermediate-room example from the accuracy audit as standalone SVG."""
import argparse
import json
import math
from pathlib import Path
import xml.etree.ElementTree as ET


def render(report_path, project_path, output_path):
    report = json.loads(Path(report_path).read_text(encoding="utf-8-sig"))
    project = json.loads(Path(project_path).read_text(encoding="utf-8-sig"))
    examples = [{e["query"]: e for e in report[b]["shortcut_examples"]} for b in ("dijkstra", "navmesh")]
    common = sorted(examples[0].keys() & examples[1].keys())
    if not common:
        raise ValueError("No shared shortcut example was recorded for both backends")
    room_records = {r["id"]: r for b in project["buildings"] for f in b.get("interior", {}).get("floors", []) for r in f.get("rooms", [])}
    room_types = {key: r.get("roomType", "Other") for key, r in room_records.items()}
    query = next((q for q in common if any(room_types.get(k.split("|", 2)[2]) == "Lab" for k in examples[1][q]["intermediate_rooms_metres"])), common[0])
    traces = [e[query] for e in examples]
    room_key = next((k for k in traces[1]["intermediate_rooms_metres"] if room_types.get(k.split("|", 2)[2]) == "Lab"), next(iter(traces[1]["intermediate_rooms_metres"])))
    building_id, level, _ = room_key.split("|", 2)
    level = int(level)
    building = next(b for b in project["buildings"] if b["id"] == building_id)
    floor = next(f for f in building["interior"]["floors"] if f["level"] == level)
    scale = project["scale"]
    bounds = [p for t in traces for p in t["points"] if p["building"] == building_id and p["floor"] == level]
    highlighted = {k.split("|", 2)[2] for t in traces for k in t["intermediate_rooms_metres"] if k.split("|")[1] == str(level)}
    bounds += [{"x": p[0], "y": p[1]} for r in floor["rooms"] if r["id"] in highlighted for p in r["footprint"]]
    xs, ys = [p["x"] for p in bounds], [p["y"] for p in bounds]
    pad = 300 / scale
    x0, x1, y0, y1 = min(xs) - pad, max(xs) + pad, min(ys) - pad, max(ys) + pad

    def clip_line(a, b):
        lo, hi = 0.0, 1.0
        for axis, lower, upper in ((0, x0, x1), (1, y0, y1)):
            delta = b[axis] - a[axis]
            if abs(delta) < 1e-12:
                if not lower <= a[axis] <= upper:
                    return None
                continue
            first, last = sorted(((lower - a[axis]) / delta, (upper - a[axis]) / delta))
            lo, hi = max(lo, first), min(hi, last)
            if lo > hi:
                return None
        return [[a[k] + (b[k] - a[k]) * t for k in (0, 1)] for t in (lo, hi)]

    def clip_polygon(poly):
        for axis, bound, minimum in ((0, x0, True), (0, x1, False), (1, y0, True), (1, y1, False)):
            result = []
            for p, q in zip(poly, poly[1:] + poly[:1]):
                pin = p[axis] >= bound if minimum else p[axis] <= bound
                qin = q[axis] >= bound if minimum else q[axis] <= bound
                if pin:
                    result.append(p)
                if pin != qin:
                    t = (bound - p[axis]) / (q[axis] - p[axis])
                    result.append([p[k] + (q[k] - p[k]) * t for k in (0, 1)])
            poly = result
        return poly

    svg = ET.Element("svg", xmlns="http://www.w3.org/2000/svg", width="1160", height="760", viewBox="0 0 1160 760")

    def add(tag, parent=svg, **attrs):
        return ET.SubElement(parent, tag, {k.replace("_", "-"): str(v) for k, v in attrs.items()})

    def text(x, y, value, size=15, fill="#1c2530", parent=svg):
        e = add("text", parent, x=x, y=y, font_family="Helvetica", font_size=size, fill=fill)
        e.text = value

    add("rect", x=0, y=0, width=1160, height=760, fill="#f5f7fa")
    text(30, 33, "Both backends can use public rooms as shortcuts", 24)
    text(30, 58, f"Actual returned routes · E2/3 level {level} · audit query {query} · authored floor-plan geometry", 14)
    from_name = room_records.get(traces[1]["from"], {}).get("name", traces[1]["from"])
    to_name = room_records.get(traces[1]["to"], {}).get("name", traces[1]["to"])
    text(30, 83, f"From {from_name} to {to_name}", 13)
    for panel, (name, trace) in enumerate(zip(("Dijkstra", "NavMesh / Detour"), traces)):
        left, top, width, height = 30 + panel * 575, 135, 545, 550
        factor = min((width - 24) / max(x1 - x0, 1), (height - 24) / max(y1 - y0, 1))
        tx = left + (width - factor * (x1 - x0)) / 2
        ty = top + (height - factor * (y1 - y0)) / 2

        def pos(p):
            return tx + (p[0] - x0) * factor, ty + (p[1] - y0) * factor

        text(left + 10, 119, name, 19)
        add("rect", x=left, y=top, width=width, height=height, rx=9, fill="white", stroke="#d4dce5")
        defs = add("defs")
        clip = add("clipPath", defs, id=f"panel{panel}")
        add("rect", clip, x=left + 1, y=top + 1, width=width - 2, height=height - 2, rx=8)
        group = add("g", clip_path=f"url(#panel{panel})")
        visited = {key.split("|", 2)[2] for key in trace["intermediate_rooms_metres"] if key.split("|")[1] == str(level)}
        for room in floor["rooms"]:
            polygon = room["footprint"]
            if room.get("closed", True):
                clipped = clip_polygon(polygon)
                if clipped:
                    add("polygon", group, points=" ".join(f"{x:.2f},{y:.2f}" for x, y in map(pos, clipped)), fill="#ffe0a3" if room["id"] in visited else "#edf1f6")
            edges = len(polygon) if room.get("closed", True) else len(polygon) - 1
            for edge in range(edges):
                a, b = polygon[edge], polygon[(edge + 1) % len(polygon)]
                length = math.dist(a, b)
                if not length:
                    continue
                openings = [o for o in room.get("openings", []) if o["edgeIndex"] == edge and o["type"] in ("door", "void")]
                gaps = [(max(0, o["offset"] / scale), min(length, (o["offset"] + o["width"]) / scale)) for o in openings]
                cuts = sorted({0, length, *(x for g in gaps for x in g)})
                for start, end in zip(cuts, cuts[1:]):
                    if any(lo <= (start + end) / 2 <= hi for lo, hi in gaps):
                        continue
                    segment = clip_line(*[[a[k] + (b[k] - a[k]) * t / length for k in (0, 1)] for t in (start, end)])
                    if segment is None:
                        continue
                    p, q = map(pos, segment)
                    add("line", group, x1=p[0], y1=p[1], x2=q[0], y2=q[1], stroke="#4a5868", stroke_width=1.5)
            if room["id"] in visited:
                centroid = [sum(p[k] for p in polygon) / len(polygon) for k in (0, 1)]
                x, y = pos(centroid)
                text(x - 25, y, room.get("roomType", "Other"), 11, "#9b4d00", group)
                code = room.get("name", "").rsplit(",", 1)
                if len(code) > 1:
                    text(x - 25, y + 14, code[-1].strip(), 11, "#9b4d00", group)
        for a, b in zip(trace["points"], trace["points"][1:]):
            if not all(p["building"] == building_id and p["floor"] == level for p in (a, b)):
                continue
            p, q = pos((a["x"], a["y"])), pos((b["x"], b["y"]))
            add("line", group, x1=p[0], y1=p[1], x2=q[0], y2=q[1], stroke="#087ac1", stroke_width=2.8, stroke_linecap="round")
        for point, colour in ((trace["points"][0], "#16835b"), (trace["points"][-1], "#8f3db4")):
            if point["floor"] == level:
                x, y = pos((point["x"], point["y"]))
                add("circle", group, cx=x, cy=y, r=5, fill=colour, stroke="white", stroke_width=1.5)
        text(left + 10, 708, f"Solid-room-wall crossings: {trace['wall_crossings']}; clearance failures: {trace['clearance_failures']}", 12)
    text(30, 738, "Orange: an intermediate room (not the start/destination). Blue: route. Green/purple: endpoints. Door gaps are left open.", 13)
    Path(output_path).write_text(ET.tostring(svg, encoding="unicode"), encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report")
    parser.add_argument("project")
    parser.add_argument("output")
    args = parser.parse_args()
    render(args.report, args.project, args.output)
