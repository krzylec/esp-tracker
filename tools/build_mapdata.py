"""Builds components/vectormap/data/world.bin (format VMP2): vector map layers + cities + airports.
Sources (public domain): Natural Earth 10m (coastline, country borders, admin-1 borders, rivers, lakes, urban areas,
major roads), OurAirports. Usage: python build_mapdata.py [cache_dir]
(default cache: esp-tracker/mapdata under %LOCALAPPDATA%, $XDG_CACHE_HOME or ~/.cache)

VMP2 layout (little endian):
  header   u32 magic 0x32504D56 ('VMP2'), u32 nrec[8] (records per kind), u32 ncity, u32 napt          (44 bytes)
  records  grouped by kind in this order: 0 coast, 1 country border, 2 admin-1 border, 3 river, 4 road, 5 lake ring, 6 urban ring, 7 runway
           (a runway is a normal 2-point record: its two ends; length and direction come from the geometry)
           each: u16 npts, int16 bbox minlon,minlat,maxlon,maxlat (centi-degrees, rounded outwards),
                 int32 lon0_e4, int32 lat0_e4 (first point, 1e-4 degree), (npts-1) x (int16 dlon, int16 dlat) in 1e-4 degree
           rings (kinds 5, 6) are closed implicitly (the last point is not repeated)
  cities   n x {int16 lon, int16 lat (centi-deg), u8 rank, u8 namelen, name}
  airports n x {int32 lon_e5, int32 lat_e5, u8 kind, char icao[4]}
"""
import csv, io, json, math, os, struct, sys, urllib.request

NE = ["https://raw.githubusercontent.com/nvkelso/natural-earth-vector/master/geojson/",
      "https://naturalearth.s3.amazonaws.com/geojson/"]
APT = "https://davidmegginson.github.io/ourairports-data/airports.csv"
RWY = "https://davidmegginson.github.io/ourairports-data/runways.csv"
PAVED = ("ASP", "CON", "PEM", "BIT", "TAR", "PAV", "MAC")
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "components", "vectormap", "data", "world.bin")
MAGIC = 0x32504D56
RING_MAX = 1500          # keep in sync with RING_MAX in components/vectormap/vectormap.c
BUDGET = 2950 * 1024     # app OTA slot is 6 MB: keep >= 600 KB free with the rest of the firmware
MIN_POP_EU = 10000     # towns: place names come from here because the map tiles carry no labels
MIN_POP_WORLD = 30000
EU_BOX = (-25.0, 45.0, 34.0, 72.0)  # lon min/max, lat min/max

# per layer: Douglas-Peucker tolerance in degrees (scaled together when the budget is exceeded)
TOL = {"coast": 0.002, "border": 0.004, "admin1": 0.006, "river": 0.005, "road": 0.006, "lake": 0.004, "urban": 0.012}
URBAN_KEEP = 3500        # largest built-up areas kept (smaller ones are invisible at radar scales)
URBAN_MAX_SPAN = 1.2     # degrees: a ring wider or taller than this is a blob, not a city


MAX_DOWNLOAD = 400 * 1024 * 1024   # the largest Natural Earth file is ~100 MB; anything bigger is not what we asked for
CSV_HEADERS = {"airports.csv": "ident", "runways.csv": "airport_ident"}


def write_atomic(path, data):
    """A crash or Ctrl+C mid-write must never leave a half file that later looks like a valid cache."""
    tmp = path + ".part"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def download(name, urls, check):
    """First URL that yields a body (capped in size) accepted by check(data) -> error text or None."""
    last = None
    for u in urls:
        try:
            req = urllib.request.Request(u + name if u.endswith("/") else u, headers={"User-Agent": "esp-tracker-mapbuild"})
            with urllib.request.urlopen(req, timeout=300) as r:
                data = r.read(MAX_DOWNLOAD + 1)
            if len(data) > MAX_DOWNLOAD:
                raise ValueError("larger than %d MB" % (MAX_DOWNLOAD >> 20))
            err = check(data)
            if err: raise ValueError(err)
            return data
        except Exception as e:
            last = e
    raise SystemExit("download failed for %s: %s" % (name, last))


def check_geojson(data):
    try:
        geo = json.loads(data)
    except ValueError as e:
        return "not valid JSON (%s)" % e
    if not isinstance(geo, dict) or not isinstance(geo.get("features"), list) or not geo["features"]:
        return "not a non-empty GeoJSON FeatureCollection"
    return None


def check_csv(name):
    def check(data):
        head = data[:512].decode("utf-8", "replace")
        return None if CSV_HEADERS[name] in head.split("\n", 1)[0] else "unexpected CSV header"
    return check


def fetch(name, urls, scratch):
    """Cached download; an incomplete or invalid cached file counts as a miss."""
    path = os.path.join(scratch, name)
    check = check_geojson if name.endswith(".geojson") else check_csv(name)
    if os.path.exists(path):
        with open(path, "rb") as f:
            data = f.read()
        if len(data) > 0 and check(data) is None:
            return data
        print("cache miss (invalid file): %s" % name)
    data = download(name, urls, check)
    write_atomic(path, data)
    return data


def default_cache_dir():
    """Per-user cache (not the shared %TEMP%, where another local user could plant files)."""
    base = os.environ.get("LOCALAPPDATA") or os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    return os.path.join(base, "esp-tracker", "mapdata")


def dp(pts, tol):
    n = len(pts)
    if n < 3: return pts
    keep = [False] * n; keep[0] = keep[-1] = True
    stack = [(0, n - 1)]
    t2 = tol * tol
    while stack:
        a, b = stack.pop()
        if b <= a + 1: continue
        x1, y1 = pts[a]; x2, y2 = pts[b]
        dx, dy = x2 - x1, y2 - y1
        d2 = dx * dx + dy * dy
        best, bi = -1.0, -1
        for i in range(a + 1, b):
            x, y = pts[i]
            if d2 == 0: d = (x - x1) ** 2 + (y - y1) ** 2
            else:
                t = ((x - x1) * dx + (y - y1) * dy) / d2
                t = 0.0 if t < 0 else 1.0 if t > 1 else t
                ex, ey = x - x1 - t * dx, y - y1 - t * dy
                d = ex * ex + ey * ey
            if d > best: best, bi = d, i
        if best > t2:
            keep[bi] = True
            stack.append((a, bi)); stack.append((bi, b))
    return [p for p, k in zip(pts, keep) if k]


def split_antimeridian(pts):
    out, cur = [], [pts[0]]
    for p in pts[1:]:
        if abs(p[0] - cur[-1][0]) > 180:
            out.append(cur); cur = []
        cur.append(p)
    out.append(cur)
    return out


def quantize(seg):
    q = []
    for x, y in seg:
        p = (round(x * 1e4), round(y * 1e4))
        if not q or q[-1] != p: q.append(p)
    # keep every delta inside int16 (+-3.2767 degrees): insert intermediate points on long segments
    out = [q[0]]
    for p in q[1:]:
        px, py = out[-1]
        steps = max(abs(p[0] - px), abs(p[1] - py)) // 30000 + 1
        for s in range(1, steps + 1):
            out.append((px + (p[0] - px) * s // steps, py + (p[1] - py) * s // steps))
    return out


def lines_from(geo, accept=None):
    """Raw (unsimplified) polylines of a LineString/MultiLineString collection, antimeridian-split."""
    res = []
    for f in geo["features"]:
        if accept and not accept(f["properties"]): continue
        g = f["geometry"]
        if not g: continue
        parts = [g["coordinates"]] if g["type"] == "LineString" else g["coordinates"] if g["type"] == "MultiLineString" else []
        for part in parts:
            pts = [(c[0], c[1]) for c in part]
            if len(pts) >= 2: res.extend(s for s in split_antimeridian(pts) if len(s) >= 2)
    return res


def rings_from(geo, accept=None, min_area=0.0):
    """Exterior rings of Polygon/MultiPolygon features (holes ignored); rings crossing the antimeridian are dropped."""
    res = []
    for f in geo["features"]:
        if accept and not accept(f["properties"]): continue
        g = f["geometry"]
        if not g: continue
        polys = [g["coordinates"]] if g["type"] == "Polygon" else g["coordinates"] if g["type"] == "MultiPolygon" else []
        for poly in polys:
            ring = [(c[0], c[1]) for c in poly[0]]
            if len(ring) > 1 and ring[0] == ring[-1]: ring = ring[:-1]
            if len(ring) < 3: continue
            if any(abs(ring[i][0] - ring[i - 1][0]) > 180 for i in range(len(ring))): continue
            xs = [p[0] for p in ring]; ys = [p[1] for p in ring]
            if (max(xs) - min(xs)) * (max(ys) - min(ys)) < min_area: continue
            res.append(ring)
    return res


def urban_rings(geo):
    """Largest ne_10m_urban_areas exterior rings; oversized rings are skipped (the encoder simplifies them strongly)."""
    cand = []
    for ring in rings_from(geo):
        xs = [p[0] for p in ring]; ys = [p[1] for p in ring]
        if max(xs) - min(xs) > URBAN_MAX_SPAN or max(ys) - min(ys) > URBAN_MAX_SPAN: continue
        area = abs(sum(ring[i - 1][0] * ring[i][1] - ring[i][0] * ring[i - 1][1] for i in range(len(ring)))) / 2
        cand.append((area, ring))
    cand.sort(key=lambda c: -c[0])
    return [r for _, r in cand[:URBAN_KEEP]]


def chain(segs):
    """Joins polylines that share end points into longer ones (Natural Earth ships many tiny pieces; every record costs
    18 bytes of header, so fewer and longer records are smaller and faster to cull)."""
    key = lambda p: (round(p[0], 5), round(p[1], 5))
    ends = {}
    for i, sg in enumerate(segs):
        ends.setdefault(key(sg[0]), []).append(i)
        ends.setdefault(key(sg[-1]), []).append(i)
    used = [False] * len(segs)
    out = []
    def take(pt):
        for j in ends.get(key(pt), []):
            if not used[j]: return j
        return None
    for i in range(len(segs)):
        if used[i]: continue
        used[i] = True
        cur = list(segs[i])
        while True:  # extend the tail
            j = take(cur[-1])
            if j is None: break
            used[j] = True
            nxt = segs[j] if key(segs[j][0]) == key(cur[-1]) else segs[j][::-1]
            cur.extend(nxt[1:])
        while True:  # extend the head
            j = take(cur[0])
            if j is None: break
            used[j] = True
            prv = segs[j] if key(segs[j][-1]) == key(cur[0]) else segs[j][::-1]
            cur = list(prv[:-1]) + cur
        out.append(cur)
    return out


LAYER_CACHE_VERSION = 6   # bump when the layer extraction below changes


def read_layer_cache(path):
    """Layers from the JSON cache, None for a missing, corrupt or outdated file (the caller rebuilds)."""
    try:
        with open(path, "rb") as f:
            doc = json.loads(f.read())
        if doc["version"] != LAYER_CACHE_VERSION: return None
        return {k: [[tuple(p) for p in seg] for seg in doc["layers"][k]] for k in KINDS}
    except (OSError, ValueError, KeyError, TypeError):
        return None


def load_layers(scratch):
    """Parses the Natural Earth files once (cached as JSON: parsing 100 MB of GeoJSON is slow)."""
    cache = os.path.join(scratch, "layers_v%d.json" % LAYER_CACHE_VERSION)
    L = read_layer_cache(cache)
    if L is not None:
        return L
    def js(name):
        return json.loads(fetch(name + ".geojson", NE, scratch))
    L = {}
    L["coast"] = lines_from(js("ne_10m_coastline"))
    L["border"] = lines_from(js("ne_10m_admin_0_boundary_lines_land"))
    L["admin1"] = lines_from(js("ne_10m_admin_1_states_provinces_lines"),
                             lambda p: (p.get("FEATURECLA") or "").startswith("Admin-1 boundary") or p.get("MIN_ZOOM", 99) <= 7)
    for k in ("border", "admin1"): L[k] = chain(L[k])
    L["river"] = lines_from(js("ne_10m_rivers_lake_centerlines"),
                            lambda p: p.get("featurecla") == "River" and p.get("scalerank", 99) <= 7)
    L["river"] = chain(L["river"])
    L["road"] = chain(lines_from(js("ne_10m_roads"), lambda p: p.get("featurecla") == "Road" and p.get("scalerank", 99) <= 4))
    L["lake"] = rings_from(js("ne_10m_lakes"), lambda p: p.get("scalerank", 99) <= 8, 0.0004)
    L["urban"] = urban_rings(js("ne_10m_urban_areas"))
    write_atomic(cache, json.dumps({"version": LAYER_CACHE_VERSION, "layers": L}, separators=(",", ":")).encode())
    return L


KINDS = ["coast", "border", "admin1", "river", "road", "lake", "urban"]
CLOSED = {"lake", "urban"}


def encode_layer(name, raw, tol):
    recs = []
    for seg in raw:
        if name in CLOSED:
            seg = dp(seg + [seg[0]], tol)[:-1]
            if len(seg) < 3: continue
        else:
            seg = dp(seg, tol)
        q = quantize(seg)
        if len(q) < (3 if name in CLOSED else 2): continue
        if name in CLOSED and len(q) > RING_MAX: continue  # the firmware's ring buffer holds RING_MAX vertices
        if name not in CLOSED and max(abs(q[-1][0] - q[0][0]), abs(q[-1][1] - q[0][1])) < 30 and len(q) < 4: continue  # < 3 km stub
        # split very long polylines (uint16 point count)
        step = 60000
        for s in range(0, len(q), step - 1 if name not in CLOSED else step):
            part = q[s:s + step]
            if len(part) < 2: continue
            xs = [p[0] for p in part]; ys = [p[1] for p in part]
            bb = (math.floor(min(xs) / 100), math.floor(min(ys) / 100), math.ceil(max(xs) / 100), math.ceil(max(ys) / 100))
            b = struct.pack("<H4hii", len(part), *bb, part[0][0], part[0][1])
            for i in range(1, len(part)):
                b += struct.pack("<hh", part[i][0] - part[i - 1][0], part[i][1] - part[i - 1][1])
            recs.append(b)
    return recs


def cities_and_airports(scratch):
    places = json.loads(fetch("ne_10m_populated_places_simple.geojson", NE, scratch))
    apts = fetch("airports.csv", [APT], scratch).decode("utf-8")
    cities = []
    for f in places["features"]:
        p = f["properties"]; pop = p.get("pop_max") or 0
        lon0, lat0 = p.get("longitude"), p.get("latitude")
        if lon0 is None: lon0, lat0 = f["geometry"]["coordinates"][:2]
        in_eu = EU_BOX[0] <= lon0 <= EU_BOX[1] and EU_BOX[2] <= lat0 <= EU_BOX[3]
        if pop < (MIN_POP_EU if in_eu else MIN_POP_WORLD): continue
        name = (p.get("nameascii") or p.get("name") or "").encode("ascii", "ignore").decode()[:20]
        if not name: continue
        lon, lat = p.get("longitude"), p.get("latitude")
        if lon is None: lon, lat = f["geometry"]["coordinates"][:2]
        cities.append((round(lon * 100), round(lat * 100), 0 if pop >= 3000000 else 1 if pop >= 700000 else 2 if pop >= 150000 else 3, name))  # rank 3: small towns
    airports = []
    for r in csv.DictReader(io.StringIO(apts)):
        ident = r["ident"]
        if len(ident) != 4 or not ident.isalpha() or not ident.isascii(): continue
        if r["type"] == "large_airport": k = 0
        elif r["type"] == "medium_airport" and r.get("scheduled_service") == "yes": k = 1
        else: continue
        airports.append((round(float(r["longitude_deg"]) * 1e5), round(float(r["latitude_deg"]) * 1e5), k, ident.upper()))
    return cities, airports


def runways_from_csv(scratch, airports):
    """Runway ends (lon_e4, lat_e4, lon_e4, lat_e4, length_ft) of the airports in the data plus paved small airfields (Europe)."""
    keep = {a[3] for a in airports}
    small = {}
    for r in csv.DictReader(io.StringIO(fetch("airports.csv", [APT], scratch).decode("utf-8"))):
        ident = r["ident"]
        if len(ident) != 4 or not ident.isalpha() or not ident.isascii() or ident.upper() in keep: continue
        if r["type"] != "small_airport": continue
        try: lon, lat = float(r["longitude_deg"]), float(r["latitude_deg"])
        except ValueError: continue
        if EU_BOX[0] <= lon <= EU_BOX[1] and EU_BOX[2] <= lat <= EU_BOX[3]: small[ident.upper()] = True
    out = []
    for r in csv.DictReader(io.StringIO(fetch("runways.csv", [RWY], scratch).decode("utf-8"))):
        ident = r["airport_ident"].upper()
        if r.get("closed") == "1": continue
        try:
            la0, lo0 = float(r["le_latitude_deg"]), float(r["le_longitude_deg"])
            la1, lo1 = float(r["he_latitude_deg"]), float(r["he_longitude_deg"])
            length = float(r["length_ft"] or 0)
        except ValueError: continue
        if ident not in keep:
            if ident not in small or length < 3000 or not any(t in r["surface"].upper() for t in PAVED): continue
        q = [(round(lo0 * 1e4), round(la0 * 1e4)), (round(lo1 * 1e4), round(la1 * 1e4))]
        if max(abs(q[1][0] - q[0][0]), abs(q[1][1] - q[0][1])) < 3: continue  # shorter than ~30 m: bad data
        if max(abs(q[1][0] - q[0][0]), abs(q[1][1] - q[0][1])) > 30000: continue  # not a runway (int16 delta)
        out.append(q)
    return out


def encode_runways(rw):
    recs = []
    for (x0, y0), (x1, y1) in rw:
        bb = (math.floor(min(x0, x1) / 100), math.floor(min(y0, y1) / 100), math.ceil(max(x0, x1) / 100), math.ceil(max(y0, y1) / 100))
        recs.append(struct.pack("<H4hii", 2, *bb, x0, y0) + struct.pack("<hh", x1 - x0, y1 - y0))
    return recs


def build(L, cities, airports, runways, scale):
    layers = {n: encode_layer(n, L[n], TOL[n] * (scale ** 0.5 if n == "coast" else scale)) for n in KINDS}
    sizes = {n: sum(len(r) for r in layers[n]) for n in KINDS}
    rwrecs = encode_runways(runways)
    head = struct.pack("<I8III", MAGIC, *[len(layers[n]) for n in KINDS], len(rwrecs), len(cities), len(airports))
    body = bytearray(head)
    for n in KINDS:
        for r in layers[n]: body += r
    for r in rwrecs: body += r
    for lon, lat, rank, name in cities:
        nb = name.encode("ascii")
        body += struct.pack("<hhBB", lon, lat, rank, len(nb)) + nb
    for lon, lat, k, ic in airports:
        body += struct.pack("<iiB", lon, lat, k) + ic.encode("ascii")
    counts = {n: len(layers[n]) for n in KINDS}
    counts["runway"] = len(rwrecs)
    return bytes(body), sizes, counts


def verify(data):
    magic = struct.unpack_from("<I", data, 0)[0]
    assert magic == MAGIC
    n = struct.unpack_from("<8I", data, 4)
    ncity, napt = struct.unpack_from("<II", data, 36)
    o, pts = 44, 0
    for cnt in n:
        for _ in range(cnt):
            npts = struct.unpack_from("<H", data, o)[0]
            o += 18 + 4 * (npts - 1); pts += npts
    for _ in range(ncity): o += 6 + data[o + 5]
    o += 13 * napt
    assert o == len(data), (o, len(data))
    print("verify ok: records per kind %s, %d points, %d cities, %d airports, %d bytes" % (list(n), pts, ncity, napt, len(data)))


if __name__ == "__main__":
    scratch = sys.argv[1] if len(sys.argv) > 1 else default_cache_dir()
    os.makedirs(scratch, exist_ok=True)
    L = load_layers(scratch)
    cities, airports = cities_and_airports(scratch)
    runways = runways_from_csv(scratch, airports)
    print("runways: %d" % len(runways))
    scale = 1.0
    while True:
        data, sizes, counts = build(L, cities, airports, runways, scale)
        print("scale %.2f: %d bytes  %s  records %s" % (scale, len(data), {k: v // 1024 for k, v in sizes.items()}, counts))
        if len(data) <= BUDGET: break
        scale *= 1.25  # coarser simplification until the budget fits
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    write_atomic(OUT, data)
    with open(OUT, "rb") as f:
        verify(f.read())
