"""Builds wallpaper/assets/ClockDigits.ttf from the clock's hand-drawn outlines."""

import json
import sys

from fontTools.fontBuilder import FontBuilder
from fontTools.misc.fixedTools import otRound
from fontTools.pens.cu2quPen import Cu2QuPen
from fontTools.pens.ttGlyphPen import TTGlyphPen

UNITS = 1000
ADVANCES = {str(digit): 850 for digit in range(10)}
ADVANCES[":"] = 360
NAMES = {digit: "zero one two three four five six seven eight nine".split()[digit] for digit in range(10)}
NAMES[":"] = "colon"


def contours_of(points):
    contours = []
    for point in points:
        code = point[2] & 0x07
        if code == 0 or not contours:
            contours.append([])
        contours[-1].append((point[0], point[1], code))
    return [contour for contour in contours if len(contour) > 1]


def add_contour(pen, contour, dx):
    def move(point):
        pen.moveTo((otRound(point[0] * UNITS + dx), otRound((1.0 - point[1]) * UNITS)))

    def line(point):
        pen.lineTo((otRound(point[0] * UNITS + dx), otRound((1.0 - point[1]) * UNITS)))

    def curve(control1, control2, end):
        pen.curveTo(
            (otRound(control1[0] * UNITS + dx), otRound((1.0 - control1[1]) * UNITS)),
            (otRound(control2[0] * UNITS + dx), otRound((1.0 - control2[1]) * UNITS)),
            (otRound(end[0] * UNITS + dx), otRound((1.0 - end[1]) * UNITS)),
        )

    move(contour[0])
    index = 1
    while index < len(contour):
        code = contour[index][2]
        if code == 3:
            curve(contour[index], contour[index + 1], contour[index + 2])
            index += 3
        else:
            line(contour[index])
            index += 1
    pen.closePath()



def signed_area(contour):
    # Shoelace over anchor points (segment ends), Y as stored (0..1).
    pts = [contour[0]]
    i = 1
    while i < len(contour):
        code = contour[i][2] & 0x07
        if code == 3:
            pts.append(contour[i + 2])
            i += 3
        else:
            pts.append(contour[i])
            i += 1
    area = 0.0
    for a, b in zip(pts, pts[1:] + pts[:1]):
        area += a[0] * b[1] - b[0] * a[1]
    return area / 2.0


def parse_segments(contour):
    segs = []
    i = 1
    while i < len(contour):
        code = contour[i][2] & 0x07
        if code == 3:
            segs.append(("cubic", contour[i], contour[i + 1], contour[i + 2]))
            i += 3
        else:
            segs.append(("line", contour[i]))
            i += 1
    return segs


def contour_starts(contour, segs):
    starts = []
    cur = contour[0]
    for seg in segs:
        starts.append(cur)
        if seg[0] == "cubic":
            cur = seg[3]
        else:
            cur = seg[1]
    return starts


def reverse_contour(contour):
    segs = parse_segments(contour)
    if not segs:
        return list(contour)
    starts = contour_starts(contour, segs)
    last = segs[-1]
    if last[0] == "cubic":
        new_start = last[3]
    else:
        new_start = last[1]
    new_pts = [(new_start[0], new_start[1], 0)]
    for idx in range(len(segs) - 1, -1, -1):
        seg = segs[idx]
        orig_start = starts[idx]
        if seg[0] == "cubic":
            c1, c2, _ = seg[1], seg[2], seg[3]
            new_pts.append((c2[0], c2[1], 3))
            new_pts.append((c1[0], c1[1], 3))
            new_pts.append((orig_start[0], orig_start[1], 3))
        else:
            new_pts.append((orig_start[0], orig_start[1], 1))
    new_pts[-1] = (new_pts[-1][0], new_pts[-1][1], new_pts[-1][2] | 0x80)
    return new_pts


def classify_contours(contours):
    # Returns list of bool: True if contour is a hole (must be reversed).
    areas = [signed_area(c) for c in contours]
    # sort indices by area desc (by abs area)
    order = sorted(range(len(contours)), key=lambda i: abs(areas[i]), reverse=True)
    holes = [False] * len(contours)
    for i in order:
        # count larger contours containing start point of contour i
        count = 0
        for j in order:
            if j == i:
                break
            # j is larger (processed earlier in order)
            if point_in_contour(contours[i][0], contours[j]):
                count += 1
        if count % 2 == 1:
            holes[i] = True
    return holes


def point_in_contour(pt, contour):
    # Ray casting over anchor points.
    pts = [contour[0]]
    i = 1
    while i < len(contour):
        code = contour[i][2] & 0x07
        if code == 3:
            pts.append(contour[i + 2])
            i += 3
        else:
            pts.append(contour[i])
            i += 1
    x, y = pt[0], pt[1]
    inside = False
    j = len(pts) - 1
    for i in range(len(pts)):
        xi, yi = pts[i][0], pts[i][1]
        xj, yj = pts[j][0], pts[j][1]
        if ((yi > y) != (yj > y)) and (x < (xj - xi) * (y - yi) / (yj - yi) + xi):
            inside = not inside
        j = i
    return inside


def build(source, target):
    outlines = json.load(open(source, encoding="utf-8"))

    glyphs = {}
    metrics = {}
    order = [".notdef"]
    glyphs[".notdef"] = TTGlyphPen(None).glyph()
    metrics[".notdef"] = (ADVANCES["0"], 0)

    for char, outline in outlines.items():
        advance = ADVANCES[char]
        left, _, width, _ = outline["bounds"]
        dx = advance / 2.0 - (left + width / 2.0) * UNITS
        flat = TTGlyphPen(None)
        pen = Cu2QuPen(flat, max_err=0.5, reverse_direction=True)
        raw_contours = contours_of(outline["points"])
        holes = classify_contours(raw_contours)
        # Every hole must run the other way round than the body, and a contour
        # inside a hole the same way as the body, whatever direction the drawing
        # gave it: a glyph is filled with the non-zero rule, so two contours that
        # turn the same way leave no hole at all.
        areas = [signed_area(contour) for contour in raw_contours]
        body = max(range(len(raw_contours)), key=lambda i: abs(areas[i]))
        body_sign = 1.0 if areas[body] >= 0.0 else -1.0
        for contour, is_hole, area in zip(raw_contours, holes, areas):
            wanted = -body_sign if is_hole else body_sign
            wound = 1.0 if area >= 0.0 else -1.0
            if wound != wanted:
                contour = reverse_contour(contour)
            add_contour(pen, contour, dx)
        name = NAMES[int(char)] if char.isdigit() else NAMES[":"]
        glyphs[name] = flat.glyph()
        metrics[name] = (advance, otRound(left * UNITS + dx))
        order.append(name)

    builder = FontBuilder(UNITS, isTTF=True)
    builder.setupGlyphOrder(order)
    builder.setupCharacterMap({ord(char): (NAMES[int(char)] if char.isdigit() else NAMES[':']) for char in outlines})
    builder.setupGlyf(glyphs)
    builder.setupHorizontalMetrics(metrics)
    builder.setupHorizontalHeader(ascent=1000, descent=0)
    builder.setupNameTable(
        {
            "familyName": "Clock Digits",
            "styleName": "Regular",
            "uniqueFontIdentifier": "ClockDigits-Regular-1.000",
            "fullName": "Clock Digits Regular",
            "psName": "ClockDigits-Regular",
            "version": "Version 1.000",
        }
    )
    builder.setupOS2(
        sTypoAscender=1000,
        sTypoDescender=0,
        sTypoLineGap=0,
        usWinAscent=1000,
        usWinDescent=0,
    )
    builder.setupPost()
    builder.save(target)
    print(f"wrote {target}: {len(outlines)} glyphs")


if __name__ == "__main__":
    build(sys.argv[1], sys.argv[2])
