"""Rewrite the .tib and .tip fixtures the place search test reads.

Written by the tile generator's own writer and never by hand, for the same
reason as test/map_points/fixtures/make_fixtures.py: a fixture written by one
implementation and read by the other is what keeps the two agreeing.

    python3 make_fixtures.py --tilegen ~/Development/xteink/mapbuilder/tilegen

The names are real, the tiles hold nothing but names. `corrupt.tib` is z11.tib
with one byte of the places layer flipped.
"""
import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD_EPOCH = 1755800000

# rank: build_config.json's place_ranks. (lat, lon, rank, name)
SETTLEMENTS = [
    (49.2231, 18.7394, 0, "Žilina"),
    (49.2100, 18.7600, 2, "Žilinská Lehota"),
    (49.1700, 18.7300, 2, "Rosina"),
    (49.1800, 18.7000, 2, "Lietavská Lúčka"),
    (49.1650, 18.6800, 2, "Lietava"),
    (49.2200, 18.7000, 2, "Hôrky"),
]
DISTRICTS = [
    (49.2231, 18.7394, 0, "Žilina"),
    (49.2060, 18.7560, 3, "Žilina"),
    (49.2350, 18.7200, 3, "Hájik"),
]
# kind, category, flags, name, lat, lon
POINTS = [
    ("landmark", "castle", 0, "Lietavský hrad", 49.1620, 18.6790),
    ("landmark", "guidepost", 0, "Lietava", 49.1652, 18.6803),
    ("safety", "hut", 0, "Chata Žilina", 49.1900, 18.8000),
    ("safety", "water", 1, "", 49.1901, 18.8001),
    ("safety", "transport", 0, "Lietava, OcÚ", 49.1655, 18.6810),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tilegen", required=True)
    args = parser.parse_args()
    sys.path.insert(0, os.path.abspath(args.tilegen))
    import name_file
    import point_enum
    import point_file
    import tiles

    def tile(z, places):
        x, y = tiles.lonlat_to_merc(49.2231, 18.7394)
        col, row = tiles._merc_to_tile_colrow(z, x, y)
        ox, oy = tiles.tile_col_origin_x(z, col), tiles.tile_row_origin_y(z, row)
        blob = b""
        for lat, lon, rank, name in places:
            px, py = tiles.lonlat_to_merc(lat, lon)
            lx, ly = tiles.quantise_point(px, py, ox, oy, tiles.coord_shift_for_zoom(z))
            blob += tiles.pack_place_record(lx, ly, rank, name)
        layers = {lid: b"" for lid in tiles.LAYER_IDS}
        layers[tiles.LAYER_PLACES] = blob
        return tiles.build_tile_file(z, col, row, ox, oy, BUILD_EPOCH, BUILD_EPOCH, layers)

    def write(name, data):
        with open(os.path.join(HERE, name), "wb") as f:
            f.write(data)

    z11 = tile(11, SETTLEMENTS)
    write("z11.tib", z11)
    write("z12.tib", tile(12, DISTRICTS))
    # Farthest first: a list that only kept the first sixteen would keep the
    # wrong ones.
    write("many.tib", tile(12, [(49.2231 - 0.001 * i, 18.7394, 2, f"Ves {i}") for i in range(39, -1, -1)]))
    needle = "Žilinská".encode()
    at = z11.index(needle)
    write("corrupt.tib", z11[:at + 4] + b"X" + z11[at + 5:])

    # A name list with more names than a few reads hold, and one flipped byte in the
    # last name of its copy: everything before it was read by then.
    def at(lat, lon):
        x, y = tiles.lonlat_to_merc(lat, lon)
        return {"x": round(x), "y": round(y)}

    listed = [{**at(lat, lon), "kind": rank, "name": name}
              for lat, lon, rank, name in SETTLEMENTS + DISTRICTS if name not in ("Rosina", "Hôrky", "Hájik")]
    listed.append({**at(49.1727, 18.7300), "kind": 2, "name": "Rosina"})
    listed += [{**at(47.0 + 0.004 * i, 17.0), "kind": 2, "name": f"Kiskunfélegyháza {i}"} for i in range(400)]
    listed.append({**at(48.2082, 16.3738), "kind": 0, "name": "Wien"})
    # Two villages of one name on two banks of a river, 400 m apart: both stay.
    listed += [{**at(lat, 14.8098), "kind": 2, "name": "Kuželj"} for lat in (45.4776, 45.4812)]
    # Neither is the tile's: one is too far away, the other is not of its rank.
    listed.append({**at(49.2000, 18.7000), "kind": 2, "name": "Hôrky"})
    listed.append({**at(49.2370, 18.7200), "kind": 2, "name": "Hájik"})
    # Better than any "Ves <n>" of many.tib.
    listed += [{**at(48.0, 18.0 + 0.1 * i), "kind": 1, "name": f"Ves {c}"} for i, c in enumerate("ABC")]
    # Sixteen towns fill the result. Of the villages after them one matches worse and
    # must only be counted, the other matches better and must come out on top.
    listed += [{**at(48.5, 18.0 + 0.1 * i), "kind": 1, "name": f"Štôlňa {chr(65 + i)}"} for i in range(16)]
    listed += [{**at(48.6, 18.0), "kind": 2, "name": "Horná Štôlňa"}]
    full = [{**at(48.6, 18.5), "kind": 2, "name": "Štôlňa"}]
    data = name_file.pack(listed, BUILD_EPOCH, (70, 43))
    write("names-exact.tin", name_file.pack(listed + full, BUILD_EPOCH, (70, 43)))
    write("names.tin", data)
    write("corrupt.tin", data[:-1] + b"X")

    # Bigger than a read buffer many times over, and every third name is one an
    # earlier record already used: the pool holds it once, so the later record
    # points back.
    big = []
    for i in range(900):
        x, y = tiles.lonlat_to_merc(49.0 + 0.0002 * i, 18.7394)
        name = f"Obora {i % 40}" if i % 3 == 0 else f"Prameň číslo {i}"
        big.append({"kind": point_enum.KIND_ID["safety"], "category": point_enum.SAFETY_CATEGORY_ID["water"],
                    "flags": 0, "x": round(x), "y": round(y), "name": name, "ele": None, "rank": 0})
    write("big.tip", point_file.pack(big, BUILD_EPOCH))

    points = []
    for kind, category, flags, name, lat, lon in POINTS:
        x, y = tiles.lonlat_to_merc(lat, lon)
        ids = point_enum.LANDMARK_CATEGORY_ID if kind == "landmark" else point_enum.SAFETY_CATEGORY_ID
        points.append({"kind": point_enum.KIND_ID[kind], "category": ids[category], "flags": flags,
                       "x": round(x), "y": round(y), "name": name, "ele": None, "rank": 0})
    shard = point_file.pack(points, BUILD_EPOCH)
    write("points.tip", shard)
    at = shard.index("Chata".encode())
    write("corrupt.tip", shard[:at] + b"c" + shard[at + 1:])


if __name__ == "__main__":
    main()
