"""Attribute already-extracted floating islands. Never change electrical or strict counts."""
from collections import Counter

import klayout.db as db

if __package__:
    from .sweep_records import sha256
else:
    from sweep_records import sha256


def layers(cell, extra=()):
    keys = [(108, 0), (3, 0), (6, 0), (17, 0), (17, 11), (206, 28),
            (84, 0), (84, 2), (84, 20), (84, 160),
            (179, 250), (179, 270), (179, 274), (159, 250), (51, 250),
            (180, 255), (180, 256), (180, 109), (180, 110)]
    regions = {}
    for key in keys + list(extra) + [(l, d) for l in (31, 32) for d in (250, 255, 256)]:
        index = cell.layout().find_layer(*key)
        regions[key] = db.Region(cell.begin_shapes_rec(index)).merged() if index is not None else db.Region()
    regions["MD"] = (regions[84, 0] - regions[84, 20] - regions[84, 160]).merged()
    regions["PO"] = (regions[17, 0] - regions[17, 11]).merged()
    return regions


def _at(region, point):
    return next((db.Region(p) for p in region.each_merged() if p.inside(point)), db.Region())


def _isolation(r, center, gate):
    od = _at(r[6, 0], center)
    box = od.bbox()
    ends = db.Region(db.Box(box.left, box.bottom, box.left + 16, box.top))
    ends.insert(db.Box(box.right - 16, box.bottom, box.right, box.top))
    active = r[6, 0] - r["PO"]
    sides = od & active
    contacts = [db.Region(p) for p in r["MD"].each_merged() if not (db.Region(p) & sides).is_empty()]
    via = r[179, 250] + r[179, 270] + r[179, 274]
    return dict(od_match=box.width() == 244 and box.height() == 76 and box.center() == center
                and (db.Region(box) ^ od).is_empty(),
                end_markers=(ends - r[206, 28]).is_empty(),
                gate_clear=not gate.is_empty() and (gate & r[84, 2]).is_empty(),
                separate_md=len(contacts) == 2 and sides.count() == 2 and all(
                    sum(not (db.Region(p) & md).is_empty() for md in contacts) == 1
                    for p in sides.each_merged()),
                md_clear=all((md & (via + r[84, 2])).is_empty() for md in contacts),
                md_local=all((md & (active - sides)).is_empty() for md in contacts))


def _compare(actual, reference, center, gate, paired):
    row = center.y // 480
    x, y = center.x - 171, row * 480
    transform = db.Trans(0, bool(row % 2), x, y + 480 * (row % 2))
    # Compare all three CPPs for pairs. A single-side island needs its own
    # half-window and still requires review of the opposing device band.
    bottom, top = y, y + 480
    if not paired:
        if center.y < y + 240:
            top = y + 240
        else:
            bottom = y + 240
    window = db.Region(db.Box(x, bottom, x + 342, top))
    core = db.Region(db.Box(x + 114, bottom, x + 228, top))
    od_span = db.Region(db.Box(x + 49, bottom, x + 293, top))

    def delta(key):
        return actual[key] ^ reference[key].transformed(transform)

    differences = {name: (delta(key) & window).area() / 4 for key, name in (
        ((6, 0), "OD"), ((206, 28), "PODE"), ((17, 0), "PO"), ((17, 11), "CPO"), ((84, 2), "MP"))}
    differences["MD_over_OD_span"] = (delta("MD") & od_span).area() / 4
    differences["CPO_center"] = (delta((17, 11)) & core).area() / 4
    differences["gate"] = (_at(reference["PO"].transformed(transform), center) ^ gate).area() / 4
    return differences


def attribute(regions, sites, library):
    counts = Counter((p["row"], p["x_nm"]) for p in sites)
    summary = {}
    if library and sites:
        layout = db.Layout()
        layout.read(str(library))
        fill = layout.cell("FILL3BWP240H8P57PDSVT")
        if not fill or abs(layout.dbu - 0.0005) > 1e-12:
            raise ValueError("expected H240 FILL3 on the 0.5nm grid")
        reference = layers(fill)
        if reference[108, 0].bbox() != db.Box(0, 0, 342, 480):
            raise ValueError("unexpected reference FILL3 footprint")
        summary.update(reference=fill.name, reference_sha256=sha256(library))
    for site in sites:
        center = db.Point(round(site["x_nm"] * 2), round(site["y_nm"] * 2))
        gate = _at(regions["PO"], center)
        check = _isolation(regions, center, gate)
        paired = counts[site["row"], site["x_nm"]] == 2
        site.update(paired=paired, isolation=check, isolated_fill3_geometry=all(check.values()), category="review")
        if not paired:
            opposite = db.Point(center.x, 480 * (2 * site["row"] + 1) - center.y)
            site["opposite_pode"] = not _at(regions[206, 28], opposite).is_empty()
        if not library:
            continue
        diff = _compare(regions, reference, center, gate, paired)
        site["xor_nm2"] = diff
        if all(check.values()) and not any(value for key, value in diff.items() if key != "CPO"):
            if not paired:
                site["category"] = "single_side_review"
            elif diff["CPO"]:
                site["category"] = "isolated_fill3_peripheral_cpo"
            else:
                site["category"] = "isolated_fill3"
    summary["counts"] = dict(Counter(p["category"] for p in sites))
    summary["columns"] = len(counts)
    return summary
