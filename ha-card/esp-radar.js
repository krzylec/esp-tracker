/*
 * ESP Radar card for Home Assistant: self-contained custom element, no dependencies.
 * Look and behaviour follow the ESP Tracker on-device radar (components/apps/flights_app.c):
 * altitude colours, aircraft silhouettes, rings and compass, rotating sweep with echo fade,
 * trails, alert / emergency rings, detail card, filters, zoom levels, FL/ft/m units.
 * Data: a sensor with an `ac` attribute in adsb.lol / airplanes.live "v2" format (esp_radar.yaml).
 * Written without ?? / ?. / spread so old wall-panel WebViews can run it.
 *
 * Minimal config:  type: custom:esp-radar-card   (all options are editable in the card editor)
 */

// ---------------------------------------------------------------- constants
const NM_KM = 1.852;
const NM_MI = 1.15078;
const FT_M = 3.28084;
const KT_KMH = 1.852;
const KT_MPH = 1.15078;
const EARTH_KM = 6371.0088;
const ZOOM_NM = [5, 10, 25, 50, 100, 150, 250, 500, 1000, 2500];
const STALE_MS = 120000;         // without a good poll this long the card says "No data"
const MAX_PROJECT_S = 30;       // never extrapolate longer than this
const MIN_PROJECT_KT = 20;       // slower aircraft are not extrapolated
const MOVING_KT = 30;            // "only moving" threshold
const MAX_TRAIL = 8;
const MAX_MISSED_UPDATES = 3;    // trail history is dropped after this many missed updates
const FRAME_MS = 33;             // ~30 fps keeps old tablets responsive
const ECHO_BASE = 0.28;          // aircraft opacity right before the beam passes
const ECHO_TAU_DEG = 150;
const BLINK_MS = 400;
const HIT_PX = 18;
const WIDE_PX = 680;             // card width from which the radar and the info panel sit side by side
const PHOTO_API = 'https://api.planespotters.net/pub/photos/hex/';
const PHOTO_EMPTY_MS = 3600000;  // an aircraft without photo is asked again after an hour
const PHOTO_ERROR_MS = 60000;    // network errors are retried after a minute
const PHOTO_CACHE_MAX = 150;
const DOT_ABOVE = 70;            // beyond this many aircraft the farthest ones become dots
const WEDGE_STEP_DEG = 360 / 256;
const SIZE_SCALE = { 1: 0.8, 2: 1.0, 3: 1.3 };
const EMERGENCY_SQUAWKS = ['7500', '7600', '7700'];

// Classic theme and aircraft colours are taken from the firmware (themes.c / flights_app.c).
const THEMES = {
  classic: { ring: '#2f3640', axis: '#1f242b', text: '#59616c', north: '#c0c8d0', wedge: '#2ab06a', beam: '#7de8a8', own: '#ffffff', edge: '#6b7a45' },
  phosphor: { ring: '#145a2a', axis: '#0c3a1a', text: '#33a85a', north: '#aaffc8', wedge: '#22cc55', beam: '#aaffc8', own: '#ffffff', edge: '#3a7a40' },
  amber: { ring: '#5a3c10', axis: '#3a2608', text: '#b07a20', north: '#ffd080', wedge: '#d08a1a', beam: '#ffd890', own: '#ffffff', edge: '#8a6a20' },
  mono: { ring: '#3a3a3a', axis: '#222222', text: '#808080', north: '#e0e0e0', wedge: '#a0a0a0', beam: '#ffffff', own: '#ffffff', edge: '#666666' },
};
const COL = {
  emergency: '#ff4d4d', alert: '#ffa030', highlight: '#ffe066', selected: '#ffffff', label: '#a0a8b2',
  single: '#3ddc84', ground: '#808890', unknown: '#b0b8c0', border: '#3a424c', muted: '#8b929c', text: '#e8eaed', title: '#3ddc84', warn: '#ffc247',
};
const ALT_COLORS = [[5000, '#3ddc84'], [15000, '#c6e03a'], [25000, '#ffc247'], [35000, '#ff8a3d']];
const ALT_TOP = '#4dd0ff';
const SPD_COLORS = [[150, '#4da3ff'], [300, '#3ddc84'], [420, '#ffc247']];
const SPD_TOP = '#ff7a45';
const SWEEP_STYLES = {
  smooth: { buckets: 24, pow: 3, dual: false },
  beam: { buckets: 3, pow: 1, dual: false },
  dual: { buckets: 14, pow: 2, dual: true },
  long: { buckets: 48, pow: 2, dual: false },
};

// One table drives sanitising, defaults and the visual editor.
// t: n number, b boolean, e enum (string values), s string.
const OPTS = [
  { k: 'range_nm', t: 'n', d: 25, min: 1, max: 2500, l: 'Radar range (nm)' },
  { k: 'data_radius_nm', t: 'n', d: 30, min: 5, max: 250, l: 'Sensor data radius (nm, dashed ring)' },
  { k: 'rings', t: 'n', d: 3, min: 1, max: 4, l: 'Range rings' },
  { k: 'theme', t: 'e', d: 'classic', v: ['classic', 'phosphor', 'amber', 'mono'], l: 'Theme' },
  { k: 'map', t: 'e', d: 'on', v: ['on', 'off'], l: 'Background map' },
  { k: 'map_style', t: 'e', d: 'esri_dark', v: ['esri_dark', 'osm_dark', 'osm_light'], l: 'Map style' },
  { k: 'map_bright', t: 'n', d: 160, min: 20, max: 250, l: 'Map brightness (%)' },
  { k: 'color_mode', t: 'e', d: 'altitude', v: ['altitude', 'speed', 'single'], l: 'Aircraft colour' },
  { k: 'icon_size', t: 'n', d: 2, min: 1, max: 3, l: 'Icon size (1-3)' },
  { k: 'labels', t: 'e', d: 'callsign', v: ['none', 'callsign', 'type', 'altitude', 'callsign_alt'], l: 'Labels' },
  { k: 'label_count', t: 'n', d: 6, min: 0, max: 20, l: 'Number of labels' },
  { k: 'label_rank', t: 'e', d: 'nearest', v: ['nearest', 'lowest', 'fastest', 'highest'], l: 'Label the' },
  { k: 'trails', t: 'e', d: '0', v: ['0', '3', '5', '8'], l: 'Trail length' },
  { k: 'smooth', t: 'b', d: true, l: 'Smooth motion between updates' },
  { k: 'sweep', t: 'b', d: true, l: 'Sweep' },
  { k: 'sweep_style', t: 'e', d: 'smooth', v: ['smooth', 'beam', 'dual', 'long'], l: 'Sweep style' },
  { k: 'sweep_s', t: 'n', d: 30, min: 25, max: 60, l: 'Seconds per sweep' },
  { k: 'hide_ground', t: 'b', d: false, l: 'Hide aircraft on the ground' },
  { k: 'hide_vehicles', t: 'b', d: true, l: 'Hide ground vehicles' },
  { k: 'only_moving', t: 'b', d: false, l: 'Only moving aircraft' },
  { k: 'max_aircraft', t: 'n', d: 60, min: 5, max: 100, l: 'Max aircraft' },
  { k: 'alt_min_ft', t: 'n', d: 0, min: 0, max: 65000, l: 'Min altitude (ft, 0 = none)' },
  { k: 'alt_max_ft', t: 'n', d: 0, min: 0, max: 65000, l: 'Max altitude (ft, 0 = none)' },
  { k: 'callsigns', t: 's', d: '', l: 'Callsign prefixes (comma separated)' },
  { k: 'callsign_only', t: 'b', d: false, l: 'Show only those callsigns' },
  { k: 'alert_nm', t: 'n', d: 0, min: 0, max: 50, l: 'Alert distance (nm, 0 = off)' },
  { k: 'unit_alt', t: 'e', d: 'fl', v: ['fl', 'ft', 'm'], l: 'Altitude unit' },
  { k: 'unit_spd', t: 'e', d: 'kt', v: ['kt', 'kmh', 'mph'], l: 'Speed unit' },
  { k: 'unit_dist', t: 'e', d: 'nm', v: ['nm', 'km', 'mi'], l: 'Distance unit' },
  { k: 'max_list', t: 'n', d: 8, min: 0, max: 30, l: 'Rows in list (0 hides it)' },
  { k: 'show_stats', t: 'b', d: true, l: 'Show statistics' },
  { k: 'photo', t: 'e', d: 'on', v: ['on', 'off'], l: 'Aircraft photo (Planespotters)' },
  { k: 'layout', t: 'e', d: 'auto', v: ['auto', 'wide', 'stacked'], l: 'Layout (wide = radar left, info right)' },
];
const DEFAULT_ENTITY = 'sensor.esp_radar_flights';

// ---------------------------------------------------------------- helpers
const rad = (d) => (d * Math.PI) / 180;
const num = (v) => (typeof v === 'number' && isFinite(v) ? v : null);
const nz = (v, d) => (v === null || v === undefined ? d : v);
const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
const esc = (s) => String(s == null ? '' : s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

function rgba(hex, a) {
  const n = parseInt(hex.slice(1), 16);
  return 'rgba(' + ((n >> 16) & 255) + ',' + ((n >> 8) & 255) + ',' + (n & 255) + ',' + a + ')';
}

function distBearingNm(lat1, lon1, lat2, lon2) {
  const p1 = rad(lat1), p2 = rad(lat2), dl = rad(lon2 - lon1);
  const a = Math.pow(Math.sin((p2 - p1) / 2), 2) + Math.cos(p1) * Math.cos(p2) * Math.pow(Math.sin(dl / 2), 2);
  const km = 2 * EARTH_KM * Math.asin(Math.min(1, Math.sqrt(a)));
  const y = Math.sin(dl) * Math.cos(p2);
  const x = Math.cos(p1) * Math.sin(p2) - Math.sin(p1) * Math.cos(p2) * Math.cos(dl);
  return { nm: km / NM_KM, brg: (Math.atan2(y, x) * 180 / Math.PI + 360) % 360 };
}

function project(lat, lon, trackDeg, km) {
  const d = km / EARTH_KM, b = rad(trackDeg), p1 = rad(lat), l1 = rad(lon);
  const p2 = Math.asin(Math.sin(p1) * Math.cos(d) + Math.cos(p1) * Math.sin(d) * Math.cos(b));
  const l2 = l1 + Math.atan2(Math.sin(b) * Math.sin(d) * Math.cos(p1), Math.cos(d) - Math.sin(p1) * Math.sin(p2));
  return { lat: p2 * 180 / Math.PI, lon: l2 * 180 / Math.PI };
}

function stepColor(table, top, v) {
  for (let i = 0; i < table.length; i++) if (v < table[i][0]) return table[i][1];
  return top;
}

// Legacy configs (km range, "units:" block) keep working.
function sanitize(raw) {
  const c = raw || {};
  const u = c.units || {};
  const legacy = { unit_alt: u.altitude, unit_spd: u.speed === 'kts' ? 'kt' : u.speed, unit_dist: u.distance };
  if (c.range_nm === undefined && num(c.range) !== null) legacy.range_nm = c.range / NM_KM;
  const out = {
    entity: c.entity || DEFAULT_ENTITY,
    title: String(c.title || 'ESP RADAR').slice(0, 40),
    location: c.location && num(c.location.lat) !== null && num(c.location.lon) !== null ? { lat: c.location.lat, lon: c.location.lon } : null,
  };
  OPTS.forEach((o) => {
    let v = c[o.k] !== undefined ? c[o.k] : legacy[o.k];
    if (v === undefined || v === null || v === '') v = o.d;
    if (o.t === 'n') { v = Number(v); v = isFinite(v) ? clamp(v, o.min, o.max) : o.d; }
    else if (o.t === 'b') v = v === true || v === 'true';
    else if (o.t === 'e') { v = String(v); if (o.v.indexOf(v) < 0) v = o.d; }
    else v = String(v).slice(0, 60);
    out[o.k] = v;
  });
  out.prefixes = out.callsigns.split(',').map((p) => p.trim().toUpperCase()).filter((p) => p);
  return out;
}

// ---------------------------------------------------------------- aircraft icons
function aircraftKind(f) {
  const cat = f.cat || '';
  if (cat === 'A7') return 'heli';
  if (cat.charAt(0) === 'C') return 'vehicle';
  if (cat === 'A1' || cat === 'A2' || cat.charAt(0) === 'B') return 'light';
  if (cat.charAt(0) === 'A' || f.type) return 'airliner';
  return 'unknown';
}

// Right half of a silhouette, mirrored to the left.
function polygon(g, right) {
  g.beginPath();
  g.moveTo(right[0][0], right[0][1]);
  for (let i = 1; i < right.length; i++) g.lineTo(right[i][0], right[i][1]);
  for (let j = right.length - 2; j > 0; j--) g.lineTo(-right[j][0], right[j][1]);
  g.closePath();
  g.fill();
}

const SHAPES = {
  airliner: [[0, -11], [1.9, -4], [10.5, 3], [10.5, 5.5], [1.9, 2.5], [1.9, 5.5], [4.8, 8], [4.8, 9.5], [0, 8]],
  light: [[0, -9], [1.6, -3], [9, 1], [9, 3], [1.6, 1.5], [1.6, 5], [3.6, 7], [3.6, 8.4], [0, 7]],
  unknown: [[0, -8], [5, 7], [0, 4]],
};

function drawIcon(g, f, scale, color, alpha) {
  const kind = aircraftKind(f);
  g.save();
  g.translate(f.x, f.y);
  g.globalAlpha = alpha;
  g.fillStyle = color;
  g.strokeStyle = color;
  if (kind === 'vehicle') {
    g.fillRect(-3, -3, 6, 6);
  } else if (kind === 'heli') {
    g.rotate(rad(f.trk || 0));
    g.beginPath(); g.arc(0, 0, 4 * scale, 0, 2 * Math.PI); g.fill();
    g.globalAlpha = alpha * 0.47;
    g.lineWidth = 1;
    g.beginPath(); g.arc(0, 0, 9 * scale, 0, 2 * Math.PI); g.stroke();
    g.globalAlpha = alpha;
    g.fillRect(-0.7 * scale, 3 * scale, 1.4 * scale, 8 * scale);
  } else {
    if (f.trk !== null) g.rotate(rad(f.trk));
    const k = scale * (f.cat === 'A5' ? 1.2 : 1);
    g.scale(k, k);
    polygon(g, SHAPES[kind]);
  }
  g.restore();
}

// ---------------------------------------------------------------- background map (raster tiles)
// Web Mercator tiles are fetched by the browser and each one is placed with an affine transform
// built from its corners projected like the aircraft (azimuthal equidistant around home).
const MAP_STYLES = {
  esri_dark: { url: 'https://server.arcgisonline.com/ArcGIS/rest/services/Canvas/World_Dark_Gray_Base/MapServer/tile/{z}/{y}/{x}', max: 16, invert: false, credit: '© Esri, HERE, Garmin, OpenStreetMap contributors' },
  osm_dark: { url: 'https://tile.openstreetmap.org/{z}/{x}/{y}.png', max: 19, invert: true, credit: '© OpenStreetMap contributors' },
  osm_light: { url: 'https://tile.openstreetmap.org/{z}/{x}/{y}.png', max: 19, invert: false, credit: '© OpenStreetMap contributors' },
};
const TILE_PX = 256;
const TILE_MESH = 4;             // sub-cells per tile side when warping a far-zoom tile onto the radar
const MAX_TILES = 36;           // lower zoom is used when a view would need more tiles
const TILE_CACHE_MAX = 300;
const M_PER_PX_Z0 = 156543.03;   // metres per pixel at zoom 0 on the equator
const M_PER_NM = 1852;
const MERC_MAX_LAT = 85;
const TILE_MARGIN = 1.15;        // extra tiles because the projections differ towards the edge

const tileCache = {};
const tileOrder = [];
let tileRev = 0;                 // bumped whenever a tile finishes loading so layers get rebuilt

const lonToX = (lon, z) => ((lon + 180) / 360) * Math.pow(2, z);
const latToY = (lat, z) => {
  const s = Math.sin(rad(clamp(lat, -MERC_MAX_LAT, MERC_MAX_LAT)));
  return (0.5 - Math.log((1 + s) / (1 - s)) / (4 * Math.PI)) * Math.pow(2, z);
};
const xToLon = (x, z) => (x / Math.pow(2, z)) * 360 - 180;
const yToLat = (y, z) => Math.atan(Math.sinh(Math.PI * (1 - (2 * y) / Math.pow(2, z)))) * 180 / Math.PI;

function getTile(st, z, x, y) {
  const n = Math.pow(2, z), tx = ((x % n) + n) % n;
  const url = st.url.replace('{s}', 'abcd'.charAt((tx + y) % 4)).replace('{z}', z).replace('{x}', tx).replace('{y}', y);
  let e = tileCache[url];
  if (!e) {
    e = tileCache[url] = { img: new Image(), ok: false, inv: null };
    e.img.onload = () => { e.ok = true; tileRev++; };
    e.img.src = url;
    tileOrder.push(url);
    if (tileOrder.length > TILE_CACHE_MAX) delete tileCache[tileOrder.shift()];
  }
  return e;
}

// Light styles are inverted per tile (a "difference" blend works in every browser, unlike canvas filters).
function tileSource(e, invert) {
  if (!invert) return e.img;
  if (!e.inv) {
    const c = document.createElement('canvas');
    c.width = c.height = TILE_PX;
    const g = c.getContext('2d');
    g.drawImage(e.img, 0, 0, TILE_PX, TILE_PX);
    g.globalCompositeOperation = 'difference';
    g.fillStyle = '#fff';
    g.fillRect(0, 0, TILE_PX, TILE_PX);
    // Inverted street colours look purple, so drop the saturation to keep the radar palette.
    g.globalCompositeOperation = 'saturation';
    g.fillStyle = '#808080';
    g.fillRect(0, 0, TILE_PX, TILE_PX);
    e.inv = c;
  }
  return e.inv;
}

function tileBox(home, range, z) {
  const n = Math.pow(2, z), coslat = Math.max(0.2, Math.cos(rad(home.lat)));
  const dlat = (range / 60) * TILE_MARGIN, dlon = Math.min(180, (range / (60 * coslat)) * TILE_MARGIN);
  const x0 = Math.floor(lonToX(home.lon - dlon, z)), x1 = Math.floor(lonToX(home.lon + dlon, z));
  const y0 = clamp(Math.floor(latToY(home.lat + dlat, z)), 0, n - 1), y1 = clamp(Math.floor(latToY(home.lat - dlat, z)), 0, n - 1);
  return { x0, x1, y0, y1, count: (x1 - x0 + 1) * (y1 - y0 + 1) };
}

// ---------------------------------------------------------------- aircraft photos (Planespotters public API, keyed by ICAO hex)
const photoCache = {};
const NO_PHOTO = { s: 'none', src: '', credit: '', link: '', until: Infinity };

function getPhoto(hex) {
  if (!/^[0-9a-f]{6}$/i.test(hex)) return NO_PHOTO;
  const k = hex.toLowerCase();
  let e = photoCache[k];
  if (e && (e.s === 'loading' || e.s === 'ok' || Date.now() < e.until)) return e;
  if (Object.keys(photoCache).length > PHOTO_CACHE_MAX) Object.keys(photoCache).forEach((x) => { delete photoCache[x]; });
  e = photoCache[k] = { s: 'loading', src: '', credit: '', link: '', until: 0 };
  const fail = (ms) => { e.s = 'none'; e.until = Date.now() + ms; };
  const x = new XMLHttpRequest();
  x.open('GET', PHOTO_API + k);
  x.timeout = 8000;
  x.onload = () => {
    try {
      const j = JSON.parse(x.responseText), p = j.photos && j.photos[0];
      const src = p && p.thumbnail_large && p.thumbnail_large.src;
      if (typeof src !== 'string' || src.indexOf('https://') !== 0) { fail(PHOTO_EMPTY_MS); return; }
      e.src = src;
      e.credit = String(p.photographer || '').slice(0, 40);
      e.link = typeof p.link === 'string' && p.link.indexOf('https://www.planespotters.net/') === 0 ? p.link : '';
      e.s = 'ok';
    } catch (err) { fail(PHOTO_ERROR_MS); }
  };
  x.onerror = x.ontimeout = () => fail(PHOTO_ERROR_MS);
  x.send();
  return e;
}

// Draws one affine-mapped triangle of a tile image; three points define the mapping exactly.
function drawTri(g, img, s, d, dpr) {
  const det = (s[1][0] - s[0][0]) * (s[2][1] - s[0][1]) - (s[2][0] - s[0][0]) * (s[1][1] - s[0][1]);
  if (!det) return;
  const lin = (p0, p1, p2) => [
    ((p1 - p0) * (s[2][1] - s[0][1]) - (p2 - p0) * (s[1][1] - s[0][1])) / det,
    ((p2 - p0) * (s[1][0] - s[0][0]) - (p1 - p0) * (s[2][0] - s[0][0])) / det,
  ];
  const X = lin(d[0].x, d[1].x, d[2].x), Y = lin(d[0].y, d[1].y, d[2].y);
  const cx = (d[0].x + d[1].x + d[2].x) / 3, cy = (d[0].y + d[1].y + d[2].y) / 3;
  g.save();
  g.setTransform(1, 0, 0, 1, 0, 0);
  g.beginPath();
  d.forEach((p, i) => {
    // Grow the clip by ~0.5 px so neighbouring triangles overlap instead of leaving hairline seams.
    const dx = p.x - cx, dy = p.y - cy, l = Math.hypot(dx, dy) || 1, k = (l + 0.5) / l;
    const px = (cx + dx * k) * dpr, py = (cy + dy * k) * dpr;
    if (i) g.lineTo(px, py); else g.moveTo(px, py);
  });
  g.closePath();
  g.clip();
  g.setTransform(dpr * X[0], dpr * Y[0], dpr * X[1], dpr * Y[1], dpr * (d[0].x - X[0] * s[0][0] - X[1] * s[0][1]), dpr * (d[0].y - Y[0] * s[0][0] - Y[1] * s[0][1]));
  g.drawImage(img, 0, 0, TILE_PX, TILE_PX);
  g.restore();
}

// Mercator tiles become curved on the radar, so each tile is a small mesh instead of one parallelogram.
function drawTileMesh(g, img, tx, ty, z, xy, dpr) {
  // Tiles of the close zoom levels are nearly straight on the radar: fewer cells there (each cell costs two clipped draws).
  const N = z >= 10 ? 1 : z >= 8 ? 2 : TILE_MESH, step = TILE_PX / N, pts = [];
  for (let j = 0; j <= N; j++) {
    const lat = yToLat(ty + j / N, z);
    for (let i = 0; i <= N; i++) pts.push(xy(lat, xToLon(tx + i / N, z)));
  }
  const P = (i, j) => pts[j * (N + 1) + i];
  for (let j = 0; j < N; j++) {
    for (let i = 0; i < N; i++) {
      const u0 = i * step, v0 = j * step, u1 = u0 + step, v1 = v0 + step;
      drawTri(g, img, [[u0, v0], [u1, v0], [u0, v1]], [P(i, j), P(i + 1, j), P(i, j + 1)], dpr);
      drawTri(g, img, [[u1, v0], [u1, v1], [u0, v1]], [P(i + 1, j), P(i + 1, j + 1), P(i, j + 1)], dpr);
    }
  }
}

// Material "flight" glyph used when an aircraft has no photo.
const PLANE_SVG = '<svg viewBox="0 0 24 24"><path d="M21 16v-2l-8-5V3.5a1.5 1.5 0 0 0-3 0V9l-8 5v2l8-2.5V19l-2 1.5V22l3.5-1 3.5 1v-1.5L13 19v-5.5z"/></svg>';

// ---------------------------------------------------------------- card
class EspRadarCard extends HTMLElement {
  constructor() {
    super();
    this.attachShadow({ mode: 'open' });
    this._hass = null;
    this._cfg = sanitize({});
    this._ac = [];
    this._stamp = Date.now();
    this._hist = {};
    this._sel = null;
    this._zoom = 2;
    this._feedBad = true;
    this._lastGood = 0;
    this._built = false;
    this._static = null;
    this._staticKey = '';
    this._fl = [];
    this._hit = [];
    this._lastFrame = 0;
    this._alertHex = null;
  }

  // Settings changed in the gear panel are stored per device (localStorage) on top of the dashboard config.
  setConfig(cfg) {
    this._raw = cfg || {};
    this._ovr = this._loadOvr();
    this._rebuild();
  }

  _storeKey() { return 'esp-radar:' + String(this._raw.title || '') + ':' + String(this._raw.entity || DEFAULT_ENTITY); }

  _loadOvr() {
    try {
      const o = JSON.parse(window.localStorage.getItem(this._storeKey()) || '{}');
      return o && typeof o === 'object' ? o : {};
    } catch (e) { return {}; }
  }

  _saveOvr() {
    try {
      if (Object.keys(this._ovr).length) window.localStorage.setItem(this._storeKey(), JSON.stringify(this._ovr));
      else window.localStorage.removeItem(this._storeKey());
    } catch (e) { /* storage blocked: settings then last until reload */ }
  }

  _rebuild() {
    const prev = this._cfg;
    this._cfg = sanitize(Object.assign({}, this._raw, this._ovr));
    // The +/- buttons override the range, so only a changed range setting resets the zoom.
    if (!prev || prev.range_nm !== this._cfg.range_nm || this._zoomUnset) {
      let best = 0;
      ZOOM_NM.forEach((z, i) => { if (Math.abs(z - this._cfg.range_nm) < Math.abs(ZOOM_NM[best] - this._cfg.range_nm)) best = i; });
      this._zoom = best;
      this._zoomUnset = false;
    }
    this._staticKey = '';
    if (!prev || prev.entity !== this._cfg.entity) {
      this._lastState = undefined;
      if (this._hass) this.hass = this._hass;
    }
    if (this._built) this._applyConfigToUi();
  }

  set hass(h) {
    this._hass = h;
    const st = h.states[this._cfg.entity];
    if (st === this._lastState) return;
    this._lastState = st;
    // adsb.lol names the list "ac", adsb.fi "aircraft"; the rest of the readsb format is identical.
    const list = st && st.state !== 'unavailable' && st.state !== 'unknown' && (st.attributes.ac || st.attributes.aircraft);
    this._feedBad = !Array.isArray(list);
    // A failed poll (rate limit, network) keeps the last aircraft on screen; "No data" appears only after STALE_MS.
    if (this._feedBad) { if (this._built) this._renderList(); return; }
    this._lastGood = Date.now();
    this._ac = list;
    this._stamp = this._lastGood;
    this._updateHistory();
    if (this._built) this._renderList();
  }

  getCardSize() { return 8; }
  static getConfigElement() { return document.createElement('esp-radar-card-editor'); }
  static getStubConfig() { return {}; }

  connectedCallback() {
    try {
      this._build();
      this._raf = requestAnimationFrame((t) => this._frame(t));
      this._timer = setInterval(() => this._renderList(), 1000);
      // Rotating the tablet changes the width; react at once where ResizeObserver exists (the 1 s timer covers the rest).
      if (window.ResizeObserver) { this._ro = new ResizeObserver(() => this._layout()); this._ro.observe(this); }
    } catch (e) {
      // Wall-panel browsers have no console, so show the reason on the card.
      this.shadowRoot.innerHTML = '<div style="color:#ff4d4d;background:#000;padding:12px;font:12px monospace">ESP Radar error: ' + esc(e && e.message) + '</div>';
    }
  }

  disconnectedCallback() {
    clearInterval(this._timer);
    cancelAnimationFrame(this._raf);
    if (this._ro) this._ro.disconnect();
    this._timer = this._raf = this._ro = null;
  }

  // ------------------------------------------------------------ UI
  _build() {
    if (this._built) return;
    this._built = true;
    this.shadowRoot.innerHTML = `
      <style>
        :host { display: block; }
        ha-card { background: #000; color: ${COL.text}; border: 1px solid ${COL.border}; padding: 12px;
          font-family: ui-monospace, 'Cascadia Mono', Consolas, monospace; overflow: hidden; }
        .head { display: flex; align-items: center; justify-content: space-between; font-size: 12px; color: ${COL.muted}; margin-bottom: 8px; gap: 8px; }
        ha-card { position: relative; }
        .gear { background: #000; color: ${COL.muted}; border: 1px solid ${COL.border}; border-radius: 6px; width: 30px; height: 26px; font: 15px monospace; cursor: pointer; padding: 0; }
        .panel { display: none; position: absolute; top: 0; left: 0; right: 0; bottom: 0; z-index: 5; background: rgba(0,0,0,0.97); overflow-y: auto; padding: 12px; box-sizing: border-box; }
        .panel h3 { margin: 0 0 8px; font-size: 14px; color: ${COL.title}; font-weight: normal; }
        .panel .hint { font-size: 11px; color: ${COL.muted}; margin-bottom: 10px; }
        .panel .row { display: flex; align-items: center; justify-content: space-between; gap: 10px; padding: 5px 0; border-bottom: 1px solid #1c2128; font-size: 12px; }
        .panel input[type=number], .panel input[type=text], .panel select { background: #000; color: ${COL.text}; border: 1px solid ${COL.border}; border-radius: 6px; padding: 4px 6px; font: 12px monospace; width: 140px; box-sizing: border-box; }
        .panel input[type=checkbox] { width: 20px; height: 20px; }
        .panel .btns { display: flex; gap: 10px; margin-top: 12px; }
        .panel .btns button { background: #000; color: ${COL.text}; border: 1px solid ${COL.border}; border-radius: 8px; padding: 6px 14px; font: 12px monospace; cursor: pointer; }
        .zoom { display: flex; align-items: center; gap: 6px; }
        .zoom button { background: #000; color: ${COL.title}; border: 1px solid ${COL.border}; border-radius: 6px; width: 30px; height: 26px; font: 16px monospace; cursor: pointer; padding: 0; }
        .wrap { position: relative; width: 100%; max-width: 560px; margin: 0 auto; }
        .wrap::before { content: ''; display: block; padding-top: 100%; }
        canvas { position: absolute; top: 0; left: 0; width: 100%; height: 100%; display: block; border-radius: 50%; }
        .side { min-width: 0; max-width: 560px; margin: 10px auto 0; }
        .wide .body { display: flex; gap: 16px; align-items: flex-start; }
        .wide .wrap { flex: 0 0 56%; width: 56%; max-width: none; margin: 0; }
        .wide .wrap { flex-basis: max(280px, min(56%, calc(100vh - 130px))); width: max(280px, min(56%, calc(100vh - 130px))); }
        .wide .side { flex: 1 1 0; margin: 0; max-width: none; }
        .mode { font-size: 11px; color: ${COL.muted}; letter-spacing: 1px; margin-bottom: 6px; }
        .photo { position: relative; width: 100%; background: #05080b; border: 1px solid ${COL.border}; border-radius: 10px; overflow: hidden; }
        .photo::before { content: ''; display: block; padding-top: 56.25%; }
        .photo img, .photo .ph { position: absolute; top: 0; left: 0; width: 100%; height: 100%; }
        .photo img { object-fit: cover; display: none; }
        .photo .ph { display: flex; align-items: center; justify-content: center; }
        .photo .ph svg { width: 38%; height: 38%; fill: ${COL.border}; }
        .credit { font-size: 10px; color: ${COL.muted}; margin-top: 3px; min-height: 12px; }
        .credit a { color: ${COL.muted}; }
        .pcall { font-size: 22px; color: #fff; margin: 6px 0 2px; }
        .pgrid { display: grid; grid-template-columns: 1fr 1fr; gap: 8px 14px; margin-top: 8px; }
        .pgrid span { display: block; font-size: 11px; color: ${COL.muted}; }
        .pgrid b { font-weight: normal; font-size: 17px; color: ${COL.text}; }
        .wide .pcall { font-size: 32px; }
        .wide .pgrid b { font-size: 22px; }
        #ltoggle { display: none; width: 100%; margin-top: 12px; background: #000; color: ${COL.muted}; border: 1px solid ${COL.border}; border-radius: 8px; padding: 6px; font: 12px monospace; cursor: pointer; }
        .wide #ltoggle { display: block; }
        .wide #lbox { display: none; }
        .wide.lopen #lbox { display: block; }
        table { width: 100%; border-collapse: collapse; margin-top: 10px; font-size: 12px; }
        th { color: ${COL.muted}; font-weight: normal; text-align: left; padding: 2px 4px; border-bottom: 1px solid #1c2128; }
        td { padding: 4px; border-bottom: 1px solid #1c2128; white-space: nowrap; }
        tr.row { cursor: pointer; } tr.row.sel td { background: #11181f; color: #fff; }
        .r { text-align: right; }
        .empty, .stats { text-align: center; color: ${COL.muted}; padding: 8px 0 0; font-size: 12px; }
        .stats b { color: ${COL.title}; font-weight: normal; }
      </style>
      <ha-card>
        <div class="head"><span id="title"></span>
          <span class="zoom"><button id="zo" type="button">-</button><span id="zl"></span><button id="zi" type="button">+</button></span>
          <span><span id="count"></span> <button class="gear" id="gear" type="button" title="Settings">&#9881;</button></span></div>
        <div class="body">
          <div class="wrap"><canvas id="cv"></canvas></div>
          <div class="side">
            <div class="mode" id="pmode"></div>
            <div class="photo" id="pbox"><div class="ph" id="pph">${PLANE_SVG}</div><img id="pimg" alt=""></div>
            <div class="credit" id="pcred"></div>
            <div class="pcall" id="pcall"></div>
            <div class="pgrid" id="pgrid"></div>
            <button id="ltoggle" type="button"></button>
            <div id="lbox"><div id="list"></div><div class="stats" id="stats"></div></div>
          </div>
        </div>
        <div class="panel" id="panel"></div>
      </ha-card>`;
    const $ = (id) => this.shadowRoot.getElementById(id);
    const cv = $('cv');
    cv.addEventListener('click', (e) => this._pick(e));
    cv.addEventListener('wheel', (e) => { e.preventDefault(); this._setZoom(this._zoom + (e.deltaY > 0 ? 1 : -1)); });
    $('zi').addEventListener('click', () => this._setZoom(this._zoom - 1));
    $('zo').addEventListener('click', () => this._setZoom(this._zoom + 1));
    $('list').addEventListener('click', (e) => {
      const tr = e.target.closest('tr[data-hex]');
      if (tr) { this._sel = this._sel === tr.dataset.hex ? null : tr.dataset.hex; this._renderList(); }
    });
    $('gear').addEventListener('click', () => this._openPanel());
    $('ltoggle').addEventListener('click', () => { this._listOpen = !this._listOpen; this._layout(); this._renderList(); });
    // A photo that fails to load falls back to the silhouette; remember it so the panel does not retry every frame.
    $('pimg').addEventListener('error', () => { this._badSrc = $('pimg').getAttribute('src'); this._pSig = ''; });
    this._applyConfigToUi();
  }

  // ------------------------------------------------------------ settings panel (per device)
  _openPanel() {
    const p = this.shadowRoot.getElementById('panel');
    p.innerHTML = '<h3>Settings</h3><div class="hint">Saved on this device only. The card editor sets the defaults.</div>' +
      OPTS.map((o) => {
        const id = 'o_' + o.k, v = this._cfg[o.k];
        let ctl;
        if (o.t === 'b') ctl = '<input type="checkbox" id="' + id + '"' + (v ? ' checked' : '') + '>';
        else if (o.t === 'e') ctl = '<select id="' + id + '">' + o.v.map((x) => '<option value="' + esc(x) + '"' + (x === v ? ' selected' : '') + '>' + esc(x) + '</option>').join('') + '</select>';
        else if (o.t === 'n') ctl = '<input type="number" id="' + id + '" min="' + o.min + '" max="' + o.max + '" step="1" value="' + esc(v) + '">';
        else ctl = '<input type="text" id="' + id + '" maxlength="60" value="' + esc(v) + '">';
        return '<div class="row"><label for="' + id + '">' + esc(o.l) + '</label>' + ctl + '</div>';
      }).join('') +
      '<div class="btns"><button type="button" id="pclose">Close</button><button type="button" id="preset">Reset to defaults</button></div>';
    p.style.display = 'block';
    p.querySelectorAll('input,select').forEach((el) => el.addEventListener('change', () => this._onSetting(el)));
    p.querySelector('#pclose').addEventListener('click', () => { p.style.display = 'none'; });
    p.querySelector('#preset').addEventListener('click', () => { this._ovr = {}; this._saveOvr(); this._rebuild(); this._openPanel(); });
  }

  _onSetting(el) {
    const o = OPTS.filter((x) => 'o_' + x.k === el.id)[0];
    if (!o) return;
    this._ovr[o.k] = o.t === 'b' ? el.checked : el.value;
    this._saveOvr();
    this._rebuild();
  }

  _applyConfigToUi() {
    this.shadowRoot.getElementById('title').textContent = this._cfg.title;
    this._setZoom(this._zoom);
  }

  _setZoom(i) {
    this._zoom = clamp(i, 0, ZOOM_NM.length - 1);
    this._staticKey = '';
    this.shadowRoot.getElementById('zl').textContent = this._fmtDistNm(ZOOM_NM[this._zoom], 0);
    this._renderList();
  }

  _pick(e) {
    const rc = e.currentTarget.getBoundingClientRect();
    const px = e.clientX - rc.left, py = e.clientY - rc.top;
    let best = null, bd = HIT_PX;
    this._hit.forEach((h) => { const d = Math.hypot(h.x - px, h.y - py); if (d < bd) { bd = d; best = h.hex; } });
    this._sel = best === this._sel ? null : best;
    this._renderList();
  }

  // ------------------------------------------------------------ units
  _fmtAlt(f) {
    if (f.ground) return 'GND';
    if (f.alt === null) return '--';
    const u = this._cfg.unit_alt;
    if (u === 'm') return Math.round(f.alt / FT_M) + ' m';
    if (u === 'fl' && f.alt >= 18000) return 'FL' + ('00' + Math.round(f.alt / 100)).slice(-3);
    return Math.round(f.alt) + ' ft';
  }
  _fmtSpd(f) {
    if (f.gs === null) return '--';
    const u = this._cfg.unit_spd;
    if (u === 'kmh') return Math.round(f.gs * KT_KMH) + ' km/h';
    if (u === 'mph') return Math.round(f.gs * KT_MPH) + ' mph';
    return Math.round(f.gs) + ' kt';
  }
  _distFactor() { return this._cfg.unit_dist === 'km' ? NM_KM : this._cfg.unit_dist === 'mi' ? NM_MI : 1; }
  _fmtDistNm(nm, dec) {
    const v = nm * this._distFactor();
    const s = v.toFixed(dec === undefined ? 1 : dec);
    return (dec === 0 ? s : s.replace(/\.0$/, '')) + ' ' + this._cfg.unit_dist;
  }

  // ------------------------------------------------------------ data
  _home() {
    if (this._cfg.location) return this._cfg.location;
    const c = this._hass && this._hass.config;
    return c ? { lat: c.latitude, lon: c.longitude } : null;
  }

  _updateHistory() {
    const seen = {};
    this._ac.forEach((a) => {
      const lat = num(a.lat), lon = num(a.lon);
      if (!a.hex || lat === null || lon === null) return;
      seen[a.hex] = true;
      const h = this._hist[a.hex] || (this._hist[a.hex] = { pts: [], miss: 0 });
      h.miss = 0;
      const last = h.pts[h.pts.length - 1];
      if (!last || Math.abs(last.lat - lat) + Math.abs(last.lon - lon) > 0.0002) {
        h.pts.push({ lat, lon });
        if (h.pts.length > MAX_TRAIL) h.pts.shift();
      }
    });
    Object.keys(this._hist).forEach((hex) => {
      if (!seen[hex] && ++this._hist[hex].miss > MAX_MISSED_UPDATES) delete this._hist[hex];
    });
  }

  // Normalise, extrapolate, filter and sort the aircraft; distance and bearing are from home.
  _compute() {
    const home = this._home();
    const c = this._cfg;
    if (!home) { this._fl = []; return; }
    const age = c.smooth ? Math.min(MAX_PROJECT_S, (Date.now() - this._stamp) / 1000) : 0;
    const out = [];
    this._ac.forEach((a) => {
      let lat = num(a.lat), lon = num(a.lon);
      if (lat === null || lon === null) return;
      const gs = num(a.gs), trk = num(a.track);
      const ground = a.alt_baro === 'ground';
      if (!ground && gs !== null && trk !== null && gs > MIN_PROJECT_KT && age > 0) {
        const p = project(lat, lon, trk, (gs * NM_KM * age) / 3600);
        lat = p.lat; lon = p.lon;
      }
      const db = distBearingNm(home.lat, home.lon, lat, lon);
      const call = String(a.flight || a.r || a.hex || '?').trim();
      out.push({
        hex: String(a.hex || ''), call, type: a.t || '', reg: a.r || '', cat: a.category || '',
        alt: ground ? 0 : nz(num(a.alt_baro), num(a.alt_geom)), ground, gs, trk, vs: num(a.baro_rate),
        sq: String(a.squawk || ''), lat, lon, nm: db.nm, brg: db.brg,
        emergency: EMERGENCY_SQUAWKS.indexOf(String(a.squawk || '')) >= 0,
        prefix: c.prefixes.some((p) => call.toUpperCase().indexOf(p) === 0),
      });
    });
    let list = out.filter((f) => {
      if (c.hide_ground && f.ground) return false;
      if (c.hide_vehicles && f.cat.charAt(0) === 'C') return false;
      if (c.only_moving && (f.gs === null || f.gs < MOVING_KT)) return false;
      if (!f.ground && f.alt !== null) {
        if (c.alt_min_ft && f.alt < c.alt_min_ft) return false;
        if (c.alt_max_ft && f.alt > c.alt_max_ft) return false;
      }
      if (c.callsign_only && c.prefixes.length && !f.prefix) return false;
      return true;
    });
    list.sort((x, y) => x.nm - y.nm);
    list = list.slice(0, c.max_aircraft);
    this._fl = list;
    this._alertHex = null;
    if (c.alert_nm > 0) {
      const hit = list.filter((f) => !f.ground && f.nm <= c.alert_nm)[0];
      if (hit) this._alertHex = hit.hex;
    }
  }

  _color(f) {
    if (f.emergency) return COL.emergency;
    if (f.ground) return COL.ground;
    const m = this._cfg.color_mode;
    if (m === 'single') return COL.single;
    if (m === 'speed') return f.gs === null ? COL.unknown : stepColor(SPD_COLORS, SPD_TOP, f.gs);
    return f.alt === null ? COL.unknown : stepColor(ALT_COLORS, ALT_TOP, f.alt);
  }

  _labelSet(vis) {
    const c = this._cfg;
    const set = {};
    if (c.labels === 'none' || !c.label_count) return set;
    let pool = vis.slice();
    if (c.label_rank !== 'nearest') {
      const key = c.label_rank === 'fastest' ? 'gs' : 'alt';
      pool = pool.filter((f) => !f.ground && f[key] !== null);
      pool.sort((x, y) => (c.label_rank === 'lowest' ? x[key] - y[key] : y[key] - x[key]));
    }
    pool.slice(0, c.label_count).forEach((f) => { set[f.hex] = true; });
    return set;
  }

  _labelText(f, forced) {
    const m = forced ? 'callsign' : this._cfg.labels;
    if (m === 'type') return f.type || f.call;
    if (m === 'altitude') return this._fmtAlt(f);
    if (m === 'callsign_alt') return f.call + ' ' + this._fmtAlt(f);
    return f.call;
  }

  // ------------------------------------------------------------ drawing
  _frame(now) {
    this._raf = requestAnimationFrame((t) => this._frame(t));
    if (now - this._lastFrame < FRAME_MS) return;
    this._lastFrame = now;
    try { this._draw(); } catch (e) { this.shadowRoot.getElementById('count').textContent = 'draw error: ' + (e && e.message); }
  }

  // Rings, compass and own position never change between frames, so they are cached.
  _buildStatic(size, dpr, R, c) {
    const cfg = this._cfg, th = THEMES[cfg.theme];
    const key = [size, dpr, cfg.theme, cfg.rings, this._zoom, cfg.unit_dist, cfg.data_radius_nm].join('|');
    if (this._static && this._staticKey === key) return this._static;
    const cv = document.createElement('canvas');
    cv.width = cv.height = Math.round(size * dpr);
    const g = cv.getContext('2d');
    g.scale(dpr, dpr);
    g.lineWidth = 1;
    g.strokeStyle = th.axis;
    g.beginPath(); g.moveTo(c - R, c); g.lineTo(c + R, c); g.moveTo(c, c - R); g.lineTo(c, c + R); g.stroke();
    g.strokeStyle = th.ring;
    g.font = '11px ui-monospace, monospace';
    const range = ZOOM_NM[this._zoom];
    for (let i = 1; i <= cfg.rings; i++) {
      const r = (R * i) / cfg.rings;
      g.beginPath(); g.arc(c, c, r, 0, 2 * Math.PI); g.stroke();
      g.fillStyle = th.text;
      g.textAlign = 'left';
      const v = ((range * i) / cfg.rings) * this._distFactor();
      const t = v < 10 ? v.toFixed(1).replace(/\.0$/, '') : String(Math.round(v));
      // The outer ring label carries the unit and sits one row below the "N".
      g.fillText(i === cfg.rings ? t + ' ' + cfg.unit_dist : t, c + 4, c - r + (i === cfg.rings ? 26 : 13));
    }
    if (range > cfg.data_radius_nm) {
      g.strokeStyle = th.edge;
      g.setLineDash([R * 0.04, R * 0.04]);
      g.beginPath(); g.arc(c, c, (R * cfg.data_radius_nm) / range, 0, 2 * Math.PI); g.stroke();
      g.setLineDash([]);
    }
    g.fillStyle = th.north;
    g.font = '13px ui-monospace, monospace';
    g.textAlign = 'center';
    g.fillText('N', c, c - R + 13); g.fillText('S', c, c + R - 4);
    g.fillText('E', c + R - 8, c + 4); g.fillText('W', c - R + 8, c + 4);
    g.strokeStyle = th.own; g.lineWidth = 2;
    g.beginPath(); g.arc(c, c, 3, 0, 2 * Math.PI); g.stroke();
    this._static = cv;
    this._staticKey = key;
    return cv;
  }

  // The tile layer is cached and only rebuilt on zoom, style or when a tile has arrived.
  _buildMap(size, dpr, c, R, range, home) {
    const cfg = this._cfg, st = MAP_STYLES[cfg.map_style];
    const key = [size, dpr, this._zoom, cfg.map_style, home.lat, home.lon, tileRev].join('|');
    if (this._mapCv && this._mapKey === key) return this._mapCv;
    let z = clamp(Math.round(Math.log((M_PER_PX_Z0 * Math.max(0.2, Math.cos(rad(home.lat))) * R) / (M_PER_NM * range)) / Math.LN2), 1, st.max);
    let box = tileBox(home, range, z);
    while (box.count > MAX_TILES && z > 1) { z--; box = tileBox(home, range, z); }
    const cv = document.createElement('canvas');
    cv.width = cv.height = Math.round(size * dpr);
    const g = cv.getContext('2d');
    g.beginPath(); g.arc(c * dpr, c * dpr, R * dpr, 0, 2 * Math.PI); g.clip();
    const xy = (lat, lon) => {
      const d = distBearingNm(home.lat, home.lon, lat, lon), r = (d.nm / range) * R;
      return { x: c + r * Math.sin(rad(d.brg)), y: c - r * Math.cos(rad(d.brg)) };
    };
    for (let ty = box.y0; ty <= box.y1; ty++) {
      for (let tx = box.x0; tx <= box.x1; tx++) {
        const e = getTile(st, z, tx, ty);
        if (!e.ok) continue;
        drawTileMesh(g, tileSource(e, st.invert), tx, ty, z, xy, dpr);
      }
    }
    this._mapCv = cv;
    this._mapKey = key;
    return cv;
  }

  _drawMap(g, size, dpr, c, R, range, home) {
    const layer = this._buildMap(size, dpr, c, R, range, home), b = this._cfg.map_bright;
    g.globalAlpha = Math.min(1, b / 100);
    g.drawImage(layer, 0, 0);
    if (b > 100) {
      g.globalCompositeOperation = 'lighter';
      g.globalAlpha = Math.min(1, (b - 100) / 100);
      g.drawImage(layer, 0, 0);
      g.globalCompositeOperation = 'source-over';
    }
    g.globalAlpha = 1;
  }

  _drawSweep(g, c, R, sweepDeg) {
    const th = THEMES[this._cfg.theme], st = SWEEP_STYLES[this._cfg.sweep_style];
    const beams = st.dual ? [0, 180] : [0];
    beams.forEach((off) => {
      for (let k = st.buckets; k >= 1; k--) {
        const f = 1 - k / (st.buckets + 1);
        const a2 = rad(sweepDeg + off - (k - 1) * WEDGE_STEP_DEG - 90);
        g.fillStyle = rgba(th.wedge, Math.pow(f, st.pow) * (5 / 32) * 3);
        g.beginPath(); g.moveTo(c, c); g.arc(c, c, R, a2 - rad(WEDGE_STEP_DEG) * 1.05, a2); g.closePath(); g.fill();
      }
      const a = rad(sweepDeg + off - 90);
      g.strokeStyle = th.beam; g.lineWidth = 1;
      g.beginPath(); g.moveTo(c, c); g.lineTo(c + R * Math.cos(a), c + R * Math.sin(a)); g.stroke();
    });
  }

  _drawTrail(g, f, home, c, R, range, color) {
    const h = this._hist[f.hex];
    const n = Math.min(Number(this._cfg.trails), MAX_TRAIL);
    if (!h || n < 1 || h.pts.length < 2) return;
    const pts = h.pts.slice(-n);
    const pos = (p) => {
      const e = (p.lon - home.lon) * Math.cos(rad(home.lat)) * 60, nn = (p.lat - home.lat) * 60;
      return { x: c + (e / range) * R, y: c - (nn / range) * R };
    };
    g.lineWidth = 1;
    let prev = pos(pts[0]);
    for (let i = 1; i < pts.length + 1; i++) {
      const cur = i < pts.length ? pos(pts[i]) : { x: f.x, y: f.y };
      g.strokeStyle = rgba(color, (40 + (150 * i) / (pts.length + 1)) / 255);
      g.beginPath(); g.moveTo(prev.x, prev.y); g.lineTo(cur.x, cur.y); g.stroke();
      prev = cur;
    }
  }

  _ring(g, f, color, r) {
    g.lineWidth = 2;
    g.strokeStyle = color;
    g.beginPath(); g.arc(f.x, f.y, r, 0, 2 * Math.PI); g.stroke();
  }

  _draw() {
    const cv = this.shadowRoot.getElementById('cv');
    const size = cv.clientWidth;
    if (!size) return;
    const dpr = window.devicePixelRatio || 1;
    if (cv.width !== Math.round(size * dpr)) cv.width = cv.height = Math.round(size * dpr);
    const g = cv.getContext('2d');
    const cfg = this._cfg, now = Date.now();
    const c = size / 2, R = c - 3;
    const range = ZOOM_NM[this._zoom];
    this._compute();
    const home = this._home();

    g.setTransform(1, 0, 0, 1, 0, 0);
    g.fillStyle = '#000';
    g.fillRect(0, 0, cv.width, cv.height);
    if (cfg.map === 'on' && home) this._drawMap(g, size, dpr, c, R, range, home);
    g.drawImage(this._buildStatic(size, dpr, R, c), 0, 0);
    g.setTransform(dpr, 0, 0, dpr, 0, 0);

    const sweepDeg = ((now / (cfg.sweep_s * 1000)) * 360) % 360;
    const dual = SWEEP_STYLES[cfg.sweep_style].dual;
    if (cfg.sweep) this._drawSweep(g, c, R, sweepDeg);

    const vis = this._fl.filter((f) => f.nm <= range);
    const labels = this._labelSet(vis);
    const blink = Math.floor(now / BLINK_MS) % 2 === 0;
    const scale = range >= 500 ? SIZE_SCALE[1] : SIZE_SCALE[cfg.icon_size];
    this._hit = [];
    vis.forEach((f) => { const r = (f.nm / range) * R; f.x = c + r * Math.sin(rad(f.brg)); f.y = c - r * Math.cos(rad(f.brg)); });

    if (home) vis.forEach((f) => this._drawTrail(g, f, home, c, R, range, this._color(f)));
    vis.forEach((f, idx) => {
      const special = f.hex === this._sel || f.emergency || f.hex === this._alertHex || f.prefix;
      const col = this._color(f);
      let alpha = 1;
      if (cfg.sweep && !special) {
        const d = (((sweepDeg - f.brg) % 360) + 360) % 360;
        alpha = ECHO_BASE + (1 - ECHO_BASE) * Math.exp(-(dual ? d % 180 : d) / ECHO_TAU_DEG);
      }
      if (vis.length > DOT_ABOVE && idx >= DOT_ABOVE && !special && !labels[f.hex]) {
        g.globalAlpha = alpha; g.fillStyle = col; g.fillRect(f.x - 1.5, f.y - 1.5, 3, 3); g.globalAlpha = 1;
      } else {
        drawIcon(g, f, scale, col, alpha);
      }
      this._hit.push({ x: f.x, y: f.y, hex: f.hex });
      if (f.hex === this._sel) this._ring(g, f, COL.selected, 15);
      else if (f.emergency) { if (blink) this._ring(g, f, COL.emergency, 15); }
      else if (f.hex === this._alertHex) this._ring(g, f, COL.alert, blink ? 17 : 14);
      else if (f.prefix) this._ring(g, f, COL.highlight, 15);
    });
    g.font = '11px ui-monospace, monospace';
    g.textAlign = 'left';
    vis.forEach((f) => {
      const forced = f.hex === this._sel;
      if (!labels[f.hex] && !forced) return;
      const t = this._labelText(f, forced && cfg.labels === 'none');
      g.fillStyle = '#04070a'; g.fillText(t, f.x + 13, f.y - 7);
      g.fillStyle = forced ? COL.selected : COL.label; g.fillText(t, f.x + 12, f.y - 8);
    });

    g.textAlign = 'center';
    g.font = '12px ui-monospace, monospace';
    const al = this._alertHex && this._fl.filter((f) => f.hex === this._alertHex)[0];
    if (al) { g.fillStyle = COL.alert; g.fillText('ALERT ' + al.call + ' ' + this._fmtDistNm(al.nm), c, c + R * 0.66); }
    else if (this._feedBad && now - this._lastGood > STALE_MS) { g.fillStyle = COL.warn; g.fillText('No data', c, c + R * 0.66); }
    if (cfg.map === 'on') {
      g.fillStyle = COL.muted;
      g.font = '9px ui-monospace, monospace';
      g.fillText(MAP_STYLES[cfg.map_style].credit, c, c + R - 17);
    }
    this.shadowRoot.getElementById('count').textContent = vis.length + ' shown';
  }

  // Side by side on wide cards, stacked otherwise; the flight table is collapsed in the wide layout.
  _layout() {
    const w = this.clientWidth, l = this._cfg.layout;
    const wide = l === 'wide' || (l === 'auto' && w >= WIDE_PX);
    const card = this.shadowRoot.querySelector('ha-card');
    card.classList.toggle('wide', wide);
    card.classList.toggle('lopen', !!this._listOpen);
  }

  // Info panel: the selected aircraft (also when it is outside the zoom range), otherwise the nearest one in range.
  // Called from _renderList (once a second and on every selection); the DOM is touched only when something changed.
  _updateInfo(vis) {
    const $ = (id) => this.shadowRoot.getElementById(id), cfg = this._cfg;
    const sel = this._sel && this._fl.filter((x) => x.hex === this._sel)[0];
    const f = sel || vis[0];
    const ph = f && cfg.photo === 'on' ? getPhoto(f.hex) : NO_PHOTO;
    const sig = f ? [f.hex, !!sel, f.call, this._fmtAlt(f), this._fmtSpd(f), this._fmtDistNm(f.nm), Math.round(f.brg), f.trk === null ? '' : Math.round(f.trk), ph.s, cfg.photo].join('|') : 'none|' + cfg.photo;
    if (sig === this._pSig) return;
    this._pSig = sig;
    const img = $('pimg'), box = $('pbox');
    box.style.display = cfg.photo === 'on' ? 'block' : 'none';
    $('pcred').style.display = cfg.photo === 'on' ? 'block' : 'none';
    const show = ph.s === 'ok' && ph.src !== this._badSrc;
    if (show && img.getAttribute('src') !== ph.src) img.setAttribute('src', ph.src);
    img.style.display = show ? 'block' : 'none';
    $('pph').style.display = show ? 'none' : 'flex';
    $('pcred').innerHTML = show ? 'Photo: ' + esc(ph.credit) + (ph.link ? ' &middot; <a href="' + esc(ph.link) + '" target="_blank" rel="noopener">Planespotters.net</a>' : ' &middot; Planespotters.net') : '';
    if (!f) {
      $('pmode').textContent = 'NO AIRCRAFT IN RANGE';
      $('pcall').textContent = '--';
      $('pgrid').innerHTML = '';
      return;
    }
    const vs = f.vs === null ? '' : f.vs > 300 ? ' ▲' : f.vs < -300 ? ' ▼' : '';
    const deg = (v) => ('00' + Math.round(v)).slice(-3) + '°';
    const cells = [
      ['Altitude', this._fmtAlt(f) + vs], ['Speed', this._fmtSpd(f)],
      ['Distance', this._fmtDistNm(f.nm) + ' · ' + deg(f.brg)], ['Track', f.trk === null ? '--' : deg(f.trk)],
      ['Type', f.type || '--'], ['Registration', f.reg || '--'],
    ];
    $('pmode').textContent = sel ? 'SELECTED (tap again to clear)' : 'NEAREST';
    const call = $('pcall');
    call.textContent = f.call;
    call.style.color = this._color(f);
    $('pgrid').innerHTML = cells.map((c) => '<div><span>' + esc(c[0]) + '</span><b>' + esc(c[1]) + '</b></div>').join('');
  }

  // ------------------------------------------------------------ list and statistics
  _renderList() {
    if (!this._built) return;
    this._layout();
    // A feed that stayed bad for STALE_MS: the last aircraft are no longer where they would be drawn.
    if (this._feedBad && this._ac.length && Date.now() - this._lastGood > STALE_MS) { this._ac = []; this._updateHistory(); }
    const range = ZOOM_NM[this._zoom];
    this._compute();
    const vis = this._fl.filter((f) => f.nm <= range);
    this._updateInfo(vis);
    this.shadowRoot.getElementById('ltoggle').textContent = 'Flights (' + vis.length + ') ' + (this._listOpen ? '▴' : '▾');
    const el = this.shadowRoot.getElementById('list');
    const cfg = this._cfg;
    if (!cfg.max_list) el.innerHTML = '';
    else if (!vis.length) el.innerHTML = '<div class="empty">No flights in range</div>';
    else {
      el.innerHTML = '<table><tr><th>Flight</th><th>Type</th><th class="r">Alt</th><th class="r">Speed</th><th class="r">Dist</th></tr>' +
        vis.slice(0, cfg.max_list).map((f) => '<tr class="row' + (f.hex === this._sel ? ' sel' : '') + '" data-hex="' + esc(f.hex) + '"><td style="color:' + this._color(f) + '">' +
          esc(f.call) + '</td><td>' + esc(f.type) + '</td><td class="r">' + esc(this._fmtAlt(f)) + '</td><td class="r">' + esc(this._fmtSpd(f)) +
          '</td><td class="r">' + esc(this._fmtDistNm(f.nm)) + '</td></tr>').join('') + '</table>';
    }
    const st = this.shadowRoot.getElementById('stats');
    if (!cfg.show_stats || !vis.length) { st.innerHTML = ''; return; }
    const air = vis.filter((f) => !f.ground);
    const top = (key) => air.filter((f) => f[key] !== null).sort((a, b) => b[key] - a[key])[0];
    const hi = top('alt'), fast = top('gs');
    st.innerHTML = '<b>' + vis.length + '</b> in range  ·  closest <b>' + esc(vis[0].call) + '</b> ' + esc(this._fmtDistNm(vis[0].nm)) +
      (hi ? '  ·  highest <b>' + esc(hi.call) + '</b> ' + esc(this._fmtAlt(hi)) : '') +
      (fast ? '  ·  fastest <b>' + esc(fast.call) + '</b> ' + esc(this._fmtSpd(fast)) : '');
  }
}

// ---------------------------------------------------------------- visual editor (HA's ha-form)
const EDITOR_SCHEMA = [
  { name: 'title', selector: { text: {} } },
  { name: 'entity', selector: { entity: { domain: 'sensor' } } },
].concat(OPTS.map((o) => {
  let selector;
  if (o.t === 'n') selector = { number: { min: o.min, max: o.max, step: 1, mode: 'box' } };
  else if (o.t === 'b') selector = { boolean: {} };
  else if (o.t === 'e') selector = { select: { mode: 'dropdown', options: o.v.map((v) => ({ value: v, label: v })) } };
  else selector = { text: {} };
  return { name: o.k, selector };
}), [
  { name: 'lat', selector: { number: { min: -90, max: 90, step: 'any', mode: 'box' } } },
  { name: 'lon', selector: { number: { min: -180, max: 180, step: 'any', mode: 'box' } } },
]);
const EDITOR_LABELS = { title: 'Title', entity: 'Flights sensor', lat: 'Latitude (empty = Home Assistant home)', lon: 'Longitude (empty = Home Assistant home)' };
OPTS.forEach((o) => { EDITOR_LABELS[o.k] = o.l; });

class EspRadarCardEditor extends HTMLElement {
  setConfig(c) { this._cfg = c || {}; this._render(); }
  set hass(h) { this._hass = h; if (this._form) this._form.hass = h; }

  _data() {
    const s = sanitize(this._cfg), d = { title: this._cfg.title, entity: s.entity };
    OPTS.forEach((o) => { d[o.k] = s[o.k]; });
    d.lat = s.location ? s.location.lat : undefined;
    d.lon = s.location ? s.location.lon : undefined;
    return d;
  }

  _render() {
    if (!this._form) {
      this._form = document.createElement('ha-form');
      this._form.schema = EDITOR_SCHEMA;
      this._form.computeLabel = (s) => EDITOR_LABELS[s.name] || s.name;
      this._form.addEventListener('value-changed', (e) => this._changed(e.detail.value));
      this.appendChild(this._form);
    }
    this._form.hass = this._hass;
    this._form.data = this._data();
  }

  // Only values that differ from the defaults are written, which keeps the YAML short.
  _changed(v) {
    const cfg = { type: 'custom:esp-radar-card' };
    if (v.title) cfg.title = v.title;
    if (v.entity && v.entity !== DEFAULT_ENTITY) cfg.entity = v.entity;
    OPTS.forEach((o) => { if (v[o.k] !== undefined && v[o.k] !== o.d) cfg[o.k] = v[o.k]; });
    if (typeof v.lat === 'number' && typeof v.lon === 'number') cfg.location = { lat: v.lat, lon: v.lon };
    this._cfg = cfg;
    this.dispatchEvent(new CustomEvent('config-changed', { detail: { config: cfg }, bubbles: true, composed: true }));
  }
}

if (!customElements.get('esp-radar-card-editor')) customElements.define('esp-radar-card-editor', EspRadarCardEditor);
if (!customElements.get('esp-radar-card')) customElements.define('esp-radar-card', EspRadarCard);
window.customCards = window.customCards || [];
window.customCards.push({ type: 'esp-radar-card', name: 'ESP Radar', description: 'Flight radar styled like the ESP Tracker device', preview: true });
