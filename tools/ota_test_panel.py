#!/usr/bin/env python3
"""Simple test panel for the online/manual firmware update on one or more ESP Tracker boards.

Run:  py tools/ota_test_panel.py            (scans the local /24 for boards; or pass --board A=192.168.1.38 --board B=... [--port 8099])
Open: http://127.0.0.1:8099

The page talks to this script (same origin), and the script forwards a fixed list of API calls to the boards.
This avoids CORS and keeps the board addresses out of the page. It listens on 127.0.0.1 only and stores nothing.
Only ONE session or person should drive a given board at a time (see CLAUDE.md).
"""
import argparse
import json
import socket
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SCAN_TIMEOUT_S = 1.0
SCAN_WORKERS = 64


def local_prefix():
    """First three octets of this PC's LAN address (no packet is sent: a UDP connect only picks the route)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0].rsplit(".", 1)[0]
    finally:
        s.close()


def probe(host):
    """Returns a board entry when host answers GET /api/status like an ESP Tracker, else None."""
    try:
        with urllib.request.urlopen("http://%s/api/status" % host, timeout=SCAN_TIMEOUT_S) as r:
            j = json.loads(r.read(65536))
        if isinstance(j, dict) and "fw" in j and "partition" in j and "int_free" in j:
            return {"name": "Board ." + host.rsplit(".", 1)[1], "host": host}
    except Exception:
        pass
    return None


def discover():
    """Scans the local /24 for ESP Trackers (read-only GETs, port 80, short timeout)."""
    pre = local_prefix()
    hosts = ["%s.%d" % (pre, i) for i in range(1, 255)]
    with ThreadPoolExecutor(SCAN_WORKERS) as ex:
        return [b for b in ex.map(probe, hosts) if b]

GET_PATHS = {"api/status", "api/diag", "api/update"}
POST_PATHS = {"api/update/check", "api/update/install", "api/ota"}
TIMEOUT_S = {"api/ota": 300}
DEFAULT_TIMEOUT_S = 12
MAX_UPLOAD = 8 * 1024 * 1024

PAGE = r"""<!doctype html><meta charset=utf-8><title>OTA test panel</title>
<style>
body{background:#000;color:#ddd;font:14px/1.4 system-ui,sans-serif;margin:16px}
h1{font-size:18px;margin:0 0 12px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(380px,1fr));gap:14px}
.card{border:1px solid #333;border-radius:8px;padding:12px;background:#0b0b0b}
.card h2{margin:0 0 8px;font-size:16px}
table{border-collapse:collapse;width:100%}td{padding:2px 6px;border-bottom:1px solid #1c1c1c}td:first-child{color:#888;width:42%}
button{background:#1d3b5c;color:#fff;border:0;border-radius:6px;padding:7px 12px;margin:6px 6px 0 0;cursor:pointer}
button:disabled{opacity:.4}button.d{background:#5c1d1d}
.ok{color:#6c6}.bad{color:#e66}.warn{color:#ec6}
progress{width:100%;margin-top:6px}
pre{background:#080808;border:1px solid #222;border-radius:6px;padding:8px;max-height:220px;overflow:auto;white-space:pre-wrap;margin:10px 0 0}
</style>
<h1>OTA test panel <span style="color:#888;font-size:12px">(local helper, talks to the boards through this script)</span></h1>
<button id=scan onclick="scan()">Scan network for boards</button> <span id=scanmsg style="color:#888"></span>
<div class=grid id=g></div>
<h2 style="font-size:15px;margin-top:18px">Event log</h2><pre id=log></pre>
<script>
const $=(s,r=document)=>r.querySelector(s);
const state={};
function log(m){const l=$('#log');l.textContent=new Date().toLocaleTimeString()+'  '+m+'\n'+l.textContent}
async function call(i,path,method,body){
  const r=await fetch('/p/'+i+'/'+path,{method:method||'GET',body});
  const t=await r.text();let j=null;try{j=JSON.parse(t)}catch(e){}
  return {status:r.status,json:j,text:t}}
function row(k,v,c){return '<tr><td>'+k+'</td><td class="'+(c||'')+'">'+v+'</td></tr>'}
function esc(s){return String(s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
async function refresh(i){
  const st=state[i];const card=$('#b'+i);
  try{
    const [s,d,u]=await Promise.all([call(i,'api/status'),call(i,'api/diag'),call(i,'api/update')]);
    const S=s.json||{},D=d.json||{},U=u.json||{};
    const ip=(S.int_free!=null);
    st.min=Math.min(st.min??1e9,S.int_free??1e9);st.n=(st.n||0)+1;
    if(st.fw&&S.fw&&st.fw!==S.fw)log(card.dataset.name+': firmware changed '+st.fw+' -> '+S.fw);
    st.fw=S.fw;
    let h='';
    h+=row('Firmware',esc(S.fw||'?'),'ok')+row('Slot',esc(S.partition||'?'))+row('Uptime',(S.uptime_s??'?')+' s');
    h+=row('Wi-Fi RSSI',(S.wifi&&S.wifi.rssi)+' dBm',(S.wifi&&S.wifi.rssi<-80)?'warn':'');
    h+=row('int_free / largest',(S.int_free)+' / '+(S.int_largest),S.int_free<25000?'bad':'');
    h+=row('int_free minimum seen',st.min+' ('+st.n+' samples)',st.min<25000?'bad':'');
    h+=row('Update state',esc(U.state||'?'),U.state==='error'?'bad':'');
    h+=row('Latest release',esc(U.latest||'-')+(U.available?' (available)':''),U.available?'ok':'');
    h+=row('Checked',U.checked_ago_s<0?'never':U.checked_ago_s+' s ago');
    if(U.error)h+=row('Update error',esc(U.error),'bad');
    const dm=D.update||{};
    h+=row('diag.update',esc(JSON.stringify(dm)));
    h+=row('diag.ota',esc(JSON.stringify(D.ota||{})));
    $('.t',card).innerHTML=h;
    const p=$('progress',card);p.style.display=(U.state==='downloading'||U.state==='installing')?'block':'none';p.value=U.progress||0;
    $('.notes',card).textContent=U.notes||'';
    st.busy=['checking','downloading','installing'].includes(U.state);
    for(const b of card.querySelectorAll('button'))b.disabled=st.busy;
    st.down=false;
  }catch(e){
    if(!st.down)log(card.dataset.name+': unreachable (reboot or Wi-Fi?)');st.down=true;
    $('.t',card).innerHTML=row('Board','unreachable','bad')}}
async function act(i,what){
  const name=$('#b'+i).dataset.name;
  if(what==='check'){const r=await call(i,'api/update/check','POST','');log(name+': check -> '+r.status+' '+r.text.slice(0,120))}
  if(what==='install'){
    if(!confirm('Install the latest release on '+name+'?'))return;
    const r=await call(i,'api/update/install','POST','');log(name+': install -> '+r.status+' '+r.text.slice(0,160))}
  if(what==='upload'){
    const f=$('#b'+i+' input[type=file]').files[0];if(!f)return log(name+': choose a .bin first');
    log(name+': uploading '+f.name+' ('+f.size+' bytes)');
    try{const r=await call(i,'api/ota','POST',f);log(name+': upload -> '+r.status+' '+r.text.slice(0,160))}
    catch(e){log(name+': upload failed: '+e)}}
  refresh(i)}
let timers=[];
async function scan(){
  $('#scan').disabled=true;$('#scanmsg').textContent='scanning (about 5 s)...';
  try{await fetch('/scan');await init();$('#scanmsg').textContent='found '+Object.keys(state).length+' board(s)'}
  catch(e){$('#scanmsg').textContent='scan failed'}
  $('#scan').disabled=false}
async function init(){
  timers.forEach(clearInterval);timers=[];for(const k in state)delete state[k];
  const bs=await (await fetch('/boards')).json();
  $('#g').innerHTML=bs.map((b,i)=>'<div class=card id=b'+i+' data-name="'+esc(b.name)+'"><h2>'+esc(b.name)+' <span style="color:#888;font-weight:400">'+esc(b.host)+'</span></h2>'+
   '<table class=t></table><progress max=100 value=0 style="display:none"></progress><pre class=notes style="max-height:90px"></pre>'+
   '<button onclick="act('+i+',\'check\')">Check for updates</button><button onclick="act('+i+',\'install\')">Install latest</button>'+
   '<div style="margin-top:8px"><input type=file accept=.bin> <button class=d onclick="act('+i+',\'upload\')">Upload .bin (manual)</button></div></div>').join('');
  bs.forEach((b,i)=>{state[i]={};refresh(i);timers.push(setInterval(()=>refresh(i),1500))})}
init();
</script>"""


def make_handler(boards):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):  # keep the console quiet
            pass

        def _send(self, code, body, ctype="application/json"):
            data = body if isinstance(body, bytes) else body.encode()
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)

        def _proxy(self, method):
            parts = self.path.split("?")[0].split("/", 3)  # ['', 'p', idx, 'api/...']
            if len(parts) != 4 or not parts[2].isdigit() or int(parts[2]) >= len(boards):
                return self._send(404, '{"error":"unknown board"}')
            path = parts[3]
            allowed = GET_PATHS if method == "GET" else POST_PATHS
            if path not in allowed:
                return self._send(404, '{"error":"path not allowed"}')
            body = None
            if method == "POST":
                n = int(self.headers.get("Content-Length") or 0)
                if n < 0 or n > MAX_UPLOAD:
                    return self._send(413, '{"error":"too large"}')
                body = self.rfile.read(n)
            host = boards[int(parts[2])]["host"]
            req = urllib.request.Request("http://%s/%s" % (host, path), data=body, method=method)
            if method == "POST":
                req.add_header("X-Tracker", "1")
            try:
                with urllib.request.urlopen(req, timeout=TIMEOUT_S.get(path, DEFAULT_TIMEOUT_S)) as r:
                    return self._send(r.status, r.read())
            except urllib.error.HTTPError as e:
                return self._send(e.code, e.read() or b"{}")
            except Exception as e:  # board rebooting, Wi-Fi drop, timeout
                return self._send(502, json.dumps({"error": "board unreachable: %s" % type(e).__name__}))

        def do_GET(self):
            if self.path == "/":
                return self._send(200, PAGE, "text/html; charset=utf-8")
            if self.path == "/boards":
                return self._send(200, json.dumps(boards))
            if self.path == "/scan":  # keeps the same list object, so the proxy sees the new boards
                found = discover()
                boards[:] = found
                return self._send(200, json.dumps(boards))
            return self._proxy("GET")

        def do_POST(self):
            return self._proxy("POST")

    return Handler


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board", action="append", default=[], metavar="NAME=HOST",
                    help="e.g. A=192.168.1.38 (repeat per board); without any, the local network is scanned for boards")
    ap.add_argument("--port", type=int, default=8099)
    a = ap.parse_args()
    boards = []
    for b in a.board:
        name, _, host = b.partition("=")
        if not name or not host or "/" in host:
            ap.error("bad --board %r, expected NAME=HOST" % b)
        boards.append({"name": name, "host": host})
    if not boards:
        print("Scanning %s.0/24 for boards ..." % local_prefix())
        boards.extend(discover())
        if not boards:
            print("No board found; use the Scan button in the page or pass --board NAME=HOST.")
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), make_handler(boards))
    print("OTA test panel: http://127.0.0.1:%d  boards: %s" % (a.port, ", ".join("%s=%s" % (b["name"], b["host"]) for b in boards)))
    srv.serve_forever()


if __name__ == "__main__":
    main()
