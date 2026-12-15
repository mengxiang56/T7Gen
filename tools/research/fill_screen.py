"""Recheck archived FILL3 sites without changing historical readback records."""
import json


def contacted_sites(gds, sites):
    import klayout.db as db
    layout = db.Layout()
    layout.read(str(gds))
    if abs(layout.dbu - 0.0005) > 1e-10:
        raise ValueError(f"unexpected H240 database unit in {gds}")
    cell = layout.top_cell()

    def layer(number, purpose):
        index = layout.find_layer(number, purpose)
        return db.Region(cell.begin_shapes_rec(index)) if index is not None else db.Region()

    poly = (layer(17, 0) - layer(17, 11)).merged()
    live = poly.overlapping(layer(84, 2))
    active = layer(6, 0)
    hits = []
    for site in sites:
        x, y = round(site["x_nm"] * 2), round(site["y_nm"] * 2)
        island = db.Region(db.Box(x - 122, y - 38, x + 122, y + 38))
        if not (island - active).is_empty():
            raise ValueError(f"missing FILL3 diffusion at {x},{y} in {gds}")
        if not (island & live).is_empty():
            hits.append((x, y))
    return hits


def screened(home, records, artifacts=False, strict=False):
    cache = {}
    for r in records:
        if r["result"] != ("artifact" if artifacts else "eligible") or (strict and not r["strict"]):
            continue
        if not r["floating"]:
            yield r
            continue
        files = r["files"]
        key = (files["gds"], files["readback"])
        if key not in cache:
            sites = json.loads((home / files["readback"]).read_bytes())["floating_sites"]
            if len(sites) != r["floating"]:
                raise ValueError(f"unmatched floating sites in {r['id']}")
            cache[key] = contacted_sites(home / files["gds"], sites)
        if not cache[key]:
            yield r
