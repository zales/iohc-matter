#include "setup_portal.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_mac.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_task_wdt.h>
#include "board_config.h"
#include "iohc_codec.h"
#include "iohc_store.h"
#include "iohc_rf.h"

namespace setup_portal {

static WebServer *server = nullptr;
static DNSServer *dns = nullptr;
static bool active = false;
static char apSsid[24] = "";
static char apPass[16] = "";
static bool rebootScheduled = false;
static uint32_t rebootAtMs = 0;
static StateChangedCb onStateChanged = nullptr;

// Local .bin upload state (active only during POST /api/ota/upload in Setup Mode)
static const esp_partition_t *webOtaPart = nullptr;
static esp_ota_handle_t webOtaHandle = 0;
static bool webOtaActive = false;
static bool webOtaFailed = false;
static uint32_t webOtaBytes = 0;
static char webOtaErr[48] = "";

static String jsonEscStr(const char *s) {
  char buf[160];
  iohc_codec::jsonEscapeBuf(s, buf, sizeof(buf));
  return String(buf);
}

static void generateApPassword(char *out, size_t len) {
  // Human-readable alphabet (excludes 0/O, 1/I/l to avoid typos if typed manually)
  static const char ALPHA[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  constexpr size_t N = sizeof(ALPHA) - 1;
  for (size_t i = 0; i < len; i++) {
    out[i] = ALPHA[esp_random() % N];
  }
  out[len] = '\0';
}

static const char INDEX_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>Somfy Matter Bridge</title>
<style>
:root{--bg:#0d1117;--card:#161d27;--sub:#10161e;--bd:#263242;--fg:#eef3f8;--mut:#8b9eb3;--acc:#3b82f6;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444}
*{box-sizing:border-box}
body{margin:0;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:var(--bg);color:var(--fg);padding:14px 12px 44px;max-width:580px;margin:0 auto}
.top{display:flex;justify-content:space-between;align-items:flex-end;margin-bottom:10px}
h1{font-size:20px;margin:0}
.ver{font-size:11px;color:var(--mut);font-family:ui-monospace,Menlo,monospace}
.kpi{display:grid;grid-template-columns:repeat(2,1fr);gap:8px;margin-bottom:12px}
.k{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:9px 11px}
.k .kl{font-size:11px;color:var(--mut)}
.k .kv{font-size:14px;font-weight:700;margin-top:2px;display:flex;align-items:center;gap:6px}
.dot{width:8px;height:8px;border-radius:50%;display:inline-block}
.d-ok{background:var(--ok)}.d-no{background:var(--warn)}
.card{background:var(--card);border:1px solid var(--bd);border-radius:14px;padding:14px;margin-bottom:12px}
.card h2{font-size:15px;margin:0 0 10px;display:flex;align-items:center;justify-content:space-between}
.badge{font-size:11px;padding:3px 8px;border-radius:999px;font-weight:600}
.b-ok{background:rgba(34,197,94,.18);color:var(--ok)}
.b-no{background:rgba(245,158,11,.18);color:var(--warn)}
.b-mv{background:rgba(59,130,246,.25);color:#93c5fd}
label{display:block;font-size:12px;color:var(--mut);margin:8px 0 4px}
input[type=text],input[type=password],input:not([type]),select{width:100%;padding:9px 11px;border-radius:10px;border:1px solid var(--bd);background:var(--sub);color:var(--fg);font-size:14px}
input[type=range]{width:100%;accent-color:var(--acc);margin:4px 0}
button{cursor:pointer;border:0;border-radius:10px;padding:9px 12px;font-size:13px;font-weight:600;color:#fff;background:var(--acc)}
button.sec{background:#253140;color:var(--fg)}
button.ok{background:var(--ok);color:#052210}
button.warn{background:var(--warn);color:#201400}
button.err{background:var(--err)}
button.sm{padding:6px 9px;font-size:12px;border-radius:8px}
button:disabled{opacity:.45;cursor:default}
.row{display:flex;gap:7px;align-items:center;flex-wrap:wrap}
.row>*{flex:1}
.row>.fix{flex:0 0 auto}
.scenes{display:grid;grid-template-columns:repeat(5,1fr);gap:6px}
.scenes button{padding:9px 4px;font-size:12px}
.list{display:flex;flex-direction:column;gap:9px;margin-top:8px}
.item{background:var(--sub);border:1px solid var(--bd);border-radius:11px;padding:10px}
.item-top{display:flex;justify-content:space-between;align-items:center;gap:8px;margin-bottom:6px}
.iname{font-weight:700;font-size:14px}
.mono{font-family:ui-monospace,Menlo,monospace;font-size:11.5px;color:var(--mut)}
.bar{height:6px;background:#1e293b;border-radius:99px;overflow:hidden;margin:4px 0 8px}
.bar>div{height:100%;background:var(--acc);transition:width .25s}
.srow{display:grid;grid-template-columns:46px 1fr 38px;align-items:center;gap:6px;font-size:12px;color:var(--mut)}
.net{display:flex;justify-content:space-between;align-items:center;padding:8px 10px;background:var(--sub);border:1px solid var(--bd);border-radius:9px;cursor:pointer;font-size:13px}
.net:hover{border-color:var(--acc)}
.tabs{display:flex;gap:6px;margin-bottom:10px}
.tabs button{flex:1;background:#1f2937;color:var(--mut);padding:8px 6px;font-size:12px}
.tabs button.act{background:var(--acc);color:#fff}
.pane{display:none}.pane.act{display:block}
.hint{font-size:12px;color:var(--mut);line-height:1.45;margin:6px 0}
.msg{font-size:12.5px;padding:8px 10px;border-radius:9px;background:#1b2638;color:#bfdbfe;margin-top:8px;display:none}
.msg.show{display:block}
details{margin-top:8px}
summary{cursor:pointer;font-size:12px;color:var(--mut)}
.cta{width:100%;padding:13px;font-size:15px;margin-top:6px}
</style>
</head>
<body>
<div class="top">
  <h1>Somfy Matter Bridge</h1>
  <div class="ver" id="hdrVer">Loading…</div>
</div>

<div class="kpi">
  <div class="k"><div class="kl">Home Wi-Fi</div><div class="kv"><span class="dot d-no" id="dWifi"></span><span id="kWifi">Not set</span></div></div>
  <div class="k"><div class="kl">Somfy 2W Key</div><div class="kv"><span class="dot d-no" id="dKey"></span><span id="kKey">Missing</span></div></div>
  <div class="k"><div class="kl">868 MHz RF</div><div class="kv" id="kRf">TX 0 / RX 0</div></div>
  <div class="k"><div class="kl">Motors &amp; RAM</div><div class="kv" id="kSys">0 dev • -- KB</div></div>
</div>

<div class="card" id="ctrlCard" style="display:none">
  <h2><span>Live Control (All)</span><span class="badge b-ok" id="bOnline">0/0 online</span></h2>
  <div class="scenes">
    <button class="ok" onclick="sceneAll('open')">▲ 100%</button>
    <button class="sec" onclick="sceneAll('shade')">☀ Shade</button>
    <button class="sec" onclick="sceneAll('close')">▼ 0%</button>
    <button class="warn" onclick="sceneAll('stop')">■ Stop</button>
    <button class="sec" onclick="sceneAll('poll')">↻ Poll</button>
  </div>
  <div id="mAll" class="msg"></div>
</div>

<div class="card">
  <h2><span>1. Home Wi-Fi</span><span id="bWifi" class="badge b-no">Not set</span></h2>
  <div class="row">
    <button class="sec" onclick="scanWifi()">Scan Networks</button>
  </div>
  <div id="wifiList" class="list"></div>
  <label>Network Name (SSID)</label>
  <input id="wSsid" placeholder="MyHomeWiFi">
  <label>Password</label>
  <input id="wPass" type="password" placeholder="Wi-Fi password">
  <div class="row" style="margin-top:10px">
    <button onclick="saveWifi()">Save Wi-Fi</button>
  </div>
  <div id="mWifi" class="msg"></div>
</div>

<div class="card">
  <h2><span>2. Somfy io-homecontrol 2W Key</span><span id="bKey" class="badge b-no">Missing</span></h2>
  <div class="tabs">
    <button class="act" onclick="tab(0,this)">From TaHoma / Remote</button>
    <button onclick="tab(1,this)">New Key</button>
    <button onclick="tab(2,this)">Manual</button>
  </div>
  <div id="p0" class="pane act">
    <div class="hint">Click <b>Start Listening</b>, then start <i>Add new io device</i> in the <b>Somfy TaHoma</b> app (or on a 2W controller). The bridge automatically captures both the system key and hub address.</div>
    <div class="row">
      <button class="warn" onclick="extractKey('start')">Start Listening (2 min)</button>
      <button class="sec fix" onclick="extractKey('stop')">Stop</button>
    </div>
    <div id="mExt" class="msg"></div>
  </div>
  <div id="p1" class="pane">
    <div class="hint">No TaHoma hub? Generate a fresh AES-128 key and pair motors using <b>Pair New Motor</b> in step 3.</div>
    <button class="warn" onclick="genKey()">Generate Random 2W Key</button>
  </div>
  <div id="p2" class="pane">
    <label>2W System Key (32 hex chars)</label>
    <input id="kHex" placeholder="0123456789abcdef0123456789abcdef">
    <label>Hub / Controller Address (6 hex, optional)</label>
    <input id="sHex" placeholder="420001">
    <div class="row" style="margin-top:10px"><button onclick="saveKey()">Save Key</button></div>
  </div>
  <div id="mKey" class="msg"></div>
</div>

<div class="card">
  <h2><span>3. Blinds, Shades &amp; Motors</span><span id="bDevs" class="badge b-no">0</span></h2>
  <div class="hint">Discover all already-paired motors in one click, or pair a new motor (hold <b>PROG</b> for 2 s on the remote until the motor jogs). Name each motor and test it with the sliders.</div>
  <div class="row">
    <button id="btnScan" onclick="scanPaired()">Find Paired (0x2A)</button>
    <button id="btnPair" class="sec" onclick="pairNew()">Pair New (0x28)</button>
  </div>
  <div id="mDev" class="msg"></div>
  <div id="devList" class="list"></div>
  <div id="sniffBox" style="display:none;margin-top:12px">
    <label>Passively sniffed motors nearby (click to add)</label>
    <div id="sniffList" class="list"></div>
  </div>
  <details>
    <summary>+ Add device manually (6-hex ID)</summary>
    <div class="row" style="margin-top:8px">
      <input id="mDst" placeholder="ID e.g. 3b56c0" style="max-width:130px">
      <input id="mLbl" placeholder="Name e.g. Living Room Blind">
    </div>
    <div class="row" style="margin-top:6px">
      <select id="mKind">
        <option value="0">Exterior Venetian Blind (Lift + Tilt)</option>
        <option value="1">Roller / Screen Shade (Lift only)</option>
        <option value="2">Awning (Lift only)</option>
      </select>
      <button class="fix" onclick="addManual()">Add</button>
    </div>
  </details>
</div>

<div class="card">
  <h2><span>4. Firmware Updates (HTTP OTA / .bin)</span><span id="bFw" class="badge b-ok">v2.0.4</span></h2>
  <label>Manifest URL (GitHub Pages / custom HTTP(S) server)</label>
  <input id="otaUrl" placeholder="https://example.com/iohc-matter/manifest.json">
  <label style="display:flex;align-items:center;gap:8px;margin-top:8px;color:var(--fg);cursor:pointer">
    <input type="checkbox" id="otaAuto" style="width:auto" onchange="saveAutoOta(this.checked)">
    <span>Automatically check and update every night at 01:00</span>
  </label>
  <div class="row" style="margin-top:8px">
    <button class="sec" onclick="saveOtaUrl()">Save URL</button>
    <button class="warn" id="btnOtaNet" onclick="startOnlineOta()">Update from Web</button>
  </div>
  <details style="margin-top:10px">
    <summary>Or upload a local firmware.bin directly from browser</summary>
    <div class="row" style="margin-top:8px">
      <input type="file" id="otaFile" accept=".bin">
      <button class="fix" id="btnOtaFile" onclick="uploadOtaBin()">Upload .bin</button>
    </div>
  </details>
  <div id="mOta" class="msg"></div>
</div>

<div class="card">
  <h2><span>5. Finish &amp; Backup</span></h2>
  <div class="hint">The bridge will reboot into <b>Matter Bridge mode</b>, connect to your home Wi-Fi, and display a <b>Matter QR code</b> for Home Assistant / Apple Home. You can return here anytime by holding <b>PRG for 2 s</b> (Matter pairing is preserved).</div>
  <button class="ok cta" id="btnFinish" onclick="finishSetup()">Finish &amp; Start Matter Bridge</button>
  <div class="row" style="margin-top:8px">
    <button class="sec" onclick="window.location='/api/backup'">Download JSON Backup</button>
  </div>
  <div id="mFin" class="msg"></div>
</div>

<script>
const $=id=>document.getElementById(id);
const esc=s=>String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
let st=null, editingDst=null;
function show(id,txt){const e=$(id);e.textContent=txt;e.className='msg show';}
function tab(n,btn){
  document.querySelectorAll('.tabs button').forEach(b=>b.classList.remove('act'));
  document.querySelectorAll('.pane').forEach(p=>p.classList.remove('act'));
  btn.classList.add('act'); $('p'+n).classList.add('act');
}
async function post(url,obj){
  const r=await fetch(url,{method:'POST',body:new URLSearchParams(obj||{})});
  return r.json();
}
async function refresh(){
  const r=await fetch('/api/state');
  st=await r.json();
  $('hdrVer').textContent=`${st.board} • ${st.fw}`;
  $('dWifi').className='dot '+(st.has_wifi?'d-ok':'d-no');
  $('kWifi').textContent=st.has_wifi?st.wifi_ssid:'Not set';
  $('bWifi').textContent=st.has_wifi?st.wifi_ssid:'Not set';
  $('bWifi').className='badge '+(st.has_wifi?'b-ok':'b-no');
  if(st.has_wifi && !$('wSsid').value) $('wSsid').value=st.wifi_ssid;

  $('dKey').className='dot '+(st.has_key?'d-ok':'d-no');
  $('kKey').textContent=st.has_key?('OK ('+st.src+')'):'Missing';
  $('bKey').textContent=st.has_key?('OK ('+st.src+')'):'Missing';
  $('bKey').className='badge '+(st.has_key?'b-ok':'b-no');
  if(st.src && !$('sHex').value) $('sHex').value=st.src;

  $('kRf').textContent=`TX ${st.tx} / RX ${st.rx}`+(st.last_rssi<-1?` (${Math.round(st.last_rssi)} dBm)`:'');
  const seenCnt=st.devices.filter(d=>d.seen).length;
  $('kSys').textContent=`${st.devices.length} dev • ${Math.round(st.free_heap/1024)} KB`;

  $('ctrlCard').style.display=(st.has_key && st.devices.length>0)?'block':'none';
  $('bOnline').textContent=`${seenCnt}/${st.devices.length} online`;

  if(st.extract_state && st.extract_state!=='idle'){
    const map={waiting:'Listening on 868 MHz for TaHoma / controller…',discovered:'Received 0x28, sending reply…',confirmed:'Waiting for key transfer…',challenge:'Performing AES challenge…',extracted:'System key captured and saved!'};
    show('mExt',map[st.extract_state]||st.extract_state);
  }

  $('bDevs').textContent=st.devices.length;
  $('bDevs').className='badge '+(st.devices.length>0?'b-ok':'b-no');
  $('btnScan').disabled=!st.has_key;
  $('btnPair').disabled=!st.has_key;
  $('bFw').textContent=st.fw;
  if(st.ota_url && !$('otaUrl').value && document.activeElement!==$('otaUrl')) $('otaUrl').value=st.ota_url;
  $('otaAuto').checked=!!st.auto_ota;
  $('btnOtaNet').disabled=!(st.has_wifi && (st.ota_url || $('otaUrl').value.trim()));
  if(!editingDst) renderDevs();
  renderSniffed();
}
function renderDevs(){
  const box=$('devList'); box.innerHTML='';
  if(!st.devices.length){
    box.innerHTML='<div class="hint">No devices yet. Click Find Paired above or move a blind with a remote.</div>';
    return;
  }
  st.devices.forEach((d,i)=>{
    const pos=d.pos>=0?d.pos:0, tilt=d.tilt>=0?d.tilt:0, hasTilt=(d.kind==0);
    const stBadge=d.moving?'<span class="badge b-mv">MOVING</span>':
      (d.seen?`<span class="mono">${d.pos>=0?d.pos+'%':'--'}${hasTilt?(' / T:'+ (d.tilt>=0?d.tilt+'%':'--')):''} • ${Math.round(d.rssi)}dBm</span>`:'<span class="mono">unknown state</span>');
    const isAutoName = /^(Blind|Žaluzie) (\d+|[0-9a-f]{6})$/i.test(d.label);
    const el=document.createElement('div'); el.className='item';
    el.innerHTML=`
      <div class="item-top">
        <div><div class="iname">${esc(d.label)}</div><div class="mono">ID ${esc(d.dst)} • ${hasTilt?'Lift + Tilt':(d.kind==2?'Awning':'Roller')}</div></div>
        <div>${stBadge}</div>
      </div>
      <div class="bar"><div style="width:${d.pos>=0?d.pos:0}%"></div></div>
      <div class="srow">
        <span>Lift</span>
        <input type="range" min="0" max="100" step="5" value="${pos}" oninput="this.nextElementSibling.textContent=this.value+'%'" onchange="setPos('${d.dst}',this.value)">
        <span class="mono">${d.pos>=0?d.pos+'%':'--'}</span>
      </div>
      ${hasTilt?`<div class="srow">
        <span>Tilt</span>
        <input type="range" min="0" max="100" step="5" value="${tilt}" oninput="this.nextElementSibling.textContent=this.value+'%'" onchange="setTilt('${d.dst}',this.value)">
        <span class="mono">${d.tilt>=0?d.tilt+'%':'--'}</span>
      </div>`:''}
      <div class="row" style="margin-top:8px">
        <button class="sec sm" onclick="testDev('${d.dst}','open')">▲</button>
        <button class="sec sm" onclick="testDev('${d.dst}','stop')">■</button>
        <button class="sec sm" onclick="testDev('${d.dst}','close')">▼</button>
        <button class="sec sm" onclick="testDev('${d.dst}','poll')">↻</button>
      </div>
      <details ${isAutoName?'open':''}>
        <summary>${isAutoName?'Name this blind (use ▲ ■ ▼ to identify it)':'Edit name / type / delete'}</summary>
        <div class="row" style="margin-top:6px">
          <input id="dl_${i}" value="${esc(d.label)}" placeholder="e.g. Living Room Blind" onfocus="editingDst='${d.dst}'" onblur="editingDst=null">
          <select id="dk_${i}" style="max-width:140px" onfocus="editingDst='${d.dst}'" onblur="editingDst=null">
            <option value="0"${d.kind==0?' selected':''}>Lift + Tilt</option>
            <option value="1"${d.kind==1?' selected':''}>Lift only</option>
            <option value="2"${d.kind==2?' selected':''}>Awning</option>
          </select>
        </div>
        <div class="row" style="margin-top:6px">
          <button class="sm" onclick="saveDev('${d.dst}',${i})">Save Name</button>
          <button class="err sm fix" onclick="delDev('${d.dst}')">Delete</button>
        </div>
      </details>`;
    box.appendChild(el);
  });
}
function renderSniffed(){
  if(!st.sniffed || !st.sniffed.length){$('sniffBox').style.display='none';return;}
  $('sniffBox').style.display='block';
  const box=$('sniffList'); box.innerHTML='';
  st.sniffed.forEach(s=>{
    const el=document.createElement('div'); el.className='net';
    el.innerHTML=`<span class="mono">${esc(s.dst)} (${Math.round(s.rssi)} dBm, ${s.hasTilt?'with tilt':'no tilt'})</span><span>+ Add</span>`;
    el.onclick=async()=>{
      const r=await post('/api/dev/save',{dst:s.dst,label:'Blind '+s.dst,kind:s.hasTilt?0:1});
      if(!r.ok) show('mDev','Device could not be saved.');
      refresh();
    };
    box.appendChild(el);
  });
}
async function sceneAll(cmd){
  show('mAll',`Sending "${cmd}" to all blinds…`);
  const r=await post('/api/all',{cmd});
  show('mAll',r.ok?`Command "${cmd}" queued.`:'Scene not queued. Check devices or try again.');
  setTimeout(refresh,1500);
}
async function setPos(dst,pos){
  show('mDev',`Setting lift ${dst} → ${pos}%…`);
  const r=await post('/api/dev/pos',{dst,pos});
  show('mDev',r.ok?`${dst}: lift ${pos}% OK`:`${dst}: no response`);
  refresh();
}
async function setTilt(dst,tilt){
  show('mDev',`Setting tilt ${dst} → ${tilt}%…`);
  const r=await post('/api/dev/tilt',{dst,tilt});
  show('mDev',r.ok?`${dst}: tilt ${tilt}% OK`:`${dst}: no response`);
  refresh();
}
async function scanWifi(){
  show('mWifi','Scanning nearby Wi-Fi networks…');
  const r=await fetch('/api/wifi_scan'); const nets=await r.json();
  const box=$('wifiList'); box.innerHTML='';
  nets.forEach(n=>{
    const d=document.createElement('div'); d.className='net';
    d.innerHTML=`<span>${esc(n.ssid)}</span><span class="mono">${n.rssi} dBm</span>`;
    d.onclick=()=>{$('wSsid').value=n.ssid;$('wPass').focus();};
    box.appendChild(d);
  });
  show('mWifi',`Found ${nets.length} network(s).`);
}
async function saveWifi(){
  const ssid=$('wSsid').value, pass=$('wPass').value;
  if(!ssid){show('mWifi','Please enter a Wi-Fi SSID.');return;}
  const r=await post('/api/wifi',{ssid,pass});
  show('mWifi',r.ok?'Wi-Fi saved to NVS.':'Save failed.');
  refresh();
}
async function extractKey(action){
  await post('/api/key/extract',{action});
  show('mExt',action==='start'?'Listening on 868 MHz for key transfer…':'Stopped.');
  refresh();
}
async function genKey(){
  if(!confirm('Generate a new random 2W key? This will overwrite the current key.')) return;
  const r=await post('/api/key/generate');
  show('mKey',r.ok?`Generated new key (hub ${r.src}).`:'Error.');
  refresh();
}
async function saveKey(){
  const key=$('kHex').value.trim(), src=$('sHex').value.trim();
  const r=await post('/api/key/set',{key,src});
  show('mKey',r.ok?'Key saved to NVS.':'Check key, node ID and NVS storage.');
  refresh();
}
async function scanPaired(){
  $('btnScan').disabled=true;
  show('mDev','Scanning 868 MHz (0x2A roll-call, ~4 s)…');
  const r=await post('/api/scan_paired');
  $('btnScan').disabled=false;
  show('mDev',r.ok?`Found ${r.count} paired device(s).`:'Scan failed.');
  refresh();
}
async function pairNew(){
  $('btnPair').disabled=true;
  show('mDev','Searching for a motor in pairing mode (0x28, ~10 s)… Press PROG.');
  const r=await post('/api/pair_new');
  $('btnPair').disabled=false;
  show('mDev',r.ok?`Motor ${r.dst} paired successfully!`:'Pairing or device save failed.');
  refresh();
}
async function saveDev(dst,i){
  const label=$('dl_'+i).value.trim(), kind=$('dk_'+i).value;
  editingDst=null;
  const r=await post('/api/dev/save',{dst,label,kind});
  show('mDev',r.ok?`Saved: ${label}`:'Device could not be saved.');
  refresh();
}
async function addManual(){
  const dst=$('mDst').value.trim(), label=$('mLbl').value.trim(), kind=$('mKind').value;
  const r=await post('/api/dev/save',{dst,label,kind});
  if(!r.ok){show('mDev','Cannot save device. Check address, device limit and NVS storage.');return;}
  $('mDst').value=''; $('mLbl').value='';
  show('mDev','Device added.');
  refresh();
}
async function delDev(dst){
  editingDst=null;
  const r=await post('/api/dev/delete',{dst});
  if(!r.ok) show('mDev','Device could not be removed.');
  refresh();
}
async function testDev(dst,cmd){
  show('mDev',`Sending ${cmd.toUpperCase()} to ${dst}…`);
  const r=await post('/api/dev/test',{dst,cmd});
  show('mDev',r.ok?`${dst}: ${cmd.toUpperCase()} OK`:`${dst}: no response`);
  refresh();
}
async function saveOtaUrl(){
  const url=$('otaUrl').value.trim();
  const r=await post('/api/ota/url',{url});
  show('mOta',r.ok?'OTA URL saved to NVS.':'Cannot save OTA URL. Check URL and NVS storage.');
  refresh();
}
async function saveAutoOta(en){
  const r=await post('/api/ota/auto',{enabled:en?'1':'0'});
  show('mOta',r.ok?(en?'Nightly automatic update check (01:00) enabled.':'Nightly automatic update check disabled.'):'Save failed.');
}
async function startOnlineOta(){
  const url=$('otaUrl').value.trim();
  if(url){
    const s=await post('/api/ota/url',{url});
    if(!s.ok){show('mOta','Cannot save OTA URL. Check URL and NVS storage.');return;}
  }
  if(!confirm('The bridge will reboot into OTA mode, download the latest firmware from the web, and return to Matter mode. Continue?')) return;
  const r=await post('/api/ota/online',{});
  show('mOta',r.ok?'Starting HTTP/HTTPS OTA update — watch progress on the E-Ink screen!':'Check Wi-Fi, OTA URL and NVS storage.');
}
async function uploadOtaBin(){
  const inp=$('otaFile');
  if(!inp.files || !inp.files.length){show('mOta','Please select a firmware.bin file.');return;}
  $('btnOtaFile').disabled=true;
  show('mOta','Uploading firmware.bin (do not disconnect power)…');
  const fd=new FormData();
  fd.append('firmware',inp.files[0]);
  try{
    const resp=await fetch('/api/ota/upload',{method:'POST',body:fd});
    const r=await resp.json();
    show('mOta',r.ok?'Firmware flashed! Bridge is rebooting…':('Error: '+(r.err||'upload failed')));
  }catch(e){
    show('mOta','Connection closed (likely rebooting after flash).');
  }
  $('btnOtaFile').disabled=false;
}
async function finishSetup(){
  if(!st.has_key || !st.devices.length){
    if(!confirm('You do not have a system key or any blinds configured yet. Start Matter anyway?')) return;
  }
  const r=await post('/api/finish');
  if(r.ok){
    show('mFin','Done! Rebooting into Matter mode — scan the Matter QR code on the E-Ink display.');
    $('btnFinish').disabled=true;
  }else show('mFin','Cannot save boot mode. Check NVS storage.');
}
refresh();
setInterval(()=>{if(!editingDst) refresh();},3500);
</script>
</body>
</html>
)rawliteral";

static String buildStateJson() {
  iohc_rf::BlindInfo snap[iohc_rf::MAX_BLINDS];
  uint8_t bCount = iohc_rf::getAllBlindsSnapshot(snap, iohc_rf::MAX_BLINDS);
  iohc_rf::DiscoveredDevice sniff[iohc_rf::MAX_SNIFFED];
  uint8_t sCount = iohc_rf::getSniffedSnapshot(sniff, iohc_rf::MAX_SNIFFED);
  iohc_rf::DiagStats diag = iohc_rf::getDiagStats();

  char hex[8];
  String s;
  s.reserve(1400);
  s += "{\"board\":\""; s += BOARD_NAME;
  s += "\",\"fw\":\"iohc-matter-2.0.4\",\"ap_ssid\":\""; s += jsonEscStr(apSsid);
  s += "\",\"has_wifi\":"; s += iohc_store::wifiSsid[0] ? "true" : "false";
  s += ",\"wifi_ssid\":\""; s += jsonEscStr(iohc_store::wifiSsid);
  s += "\",\"ota_url\":\""; s += jsonEscStr(iohc_store::otaManifestUrl);
  s += "\",\"auto_ota\":"; s += iohc_store::autoOtaEnabled ? "true" : "false";
  s += ",\"has_key\":"; s += iohc_store::hasSystemKey ? "true" : "false";
  s += ",\"src\":\""; s += iohc_codec::toHexBuf(iohc_store::srcAddr, 3, hex, sizeof(hex));
  s += "\",\"extract_state\":\""; s += iohc_rf::getExtractStateStr();
  s += "\",\"tx\":"; s += String((unsigned long)diag.txCount);
  s += ",\"rx\":"; s += String((unsigned long)diag.rxCount);
  s += ",\"last_rssi\":"; s += String(diag.lastRssi, 1);
  s += ",\"free_heap\":"; s += String((unsigned)ESP.getFreeHeap());
  s += ",\"devices\":[";
  for (uint8_t i = 0; i < bCount; i++) {
    if (i) s += ',';
    const auto &b = snap[i];
    s += "{\"dst\":\""; s += iohc_codec::toHexBuf(b.dst, 3, hex, sizeof(hex));
    s += "\",\"label\":\""; s += jsonEscStr(b.label);
    s += "\",\"shortName\":\""; s += jsonEscStr(b.name);
    s += "\",\"kind\":"; s += String(b.kind);
    s += ",\"pos\":"; s += String(b.pos);
    s += ",\"tilt\":"; s += String(b.tilt);
    s += ",\"seen\":"; s += b.seen ? "true" : "false";
    s += ",\"moving\":"; s += (b.state == 4) ? "true" : "false";
    s += ",\"rssi\":"; s += String(b.rssi, 1);
    s += '}';
  }
  s += "],\"sniffed\":[";
  bool firstS = true;
  for (uint8_t i = 0; i < sCount; i++) {
    const auto &d = sniff[i];
    if (iohc_store::findDevice(d.dst) >= 0) continue;
    if (!firstS) s += ',';
    firstS = false;
    s += "{\"dst\":\""; s += iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex));
    s += "\",\"rssi\":"; s += String(d.rssi, 1);
    s += ",\"hasTilt\":"; s += d.hasTilt ? "true" : "false";
    s += '}';
  }
  s += "]}";
  return s;
}

static String buildBackupJson() {
  char hex[36];
  String s;
  s.reserve(1024);
  s += "{\n  \"fw\": \"iohc-matter-2.0.4\",\n  \"src\": \"";
  s += iohc_codec::toHexBuf(iohc_store::srcAddr, 3, hex, sizeof(hex));
  s += "\",\n  \"system_key\": \"";
  if (iohc_store::hasSystemKey) s += iohc_codec::toHexBuf(iohc_store::systemKey, 16, hex, sizeof(hex));
  s += "\",\n  \"wifi_ssid\": \"";
  s += jsonEscStr(iohc_store::wifiSsid);
  s += "\",\n  \"devices\": [\n";
  for (uint8_t i = 0; i < iohc_store::deviceCount; i++) {
    const auto &e = iohc_store::devices[i];
    if (i) s += ",\n";
    s += "    {\"dst\":\""; s += iohc_codec::toHexBuf(e.dst, 3, hex, sizeof(hex));
    s += "\",\"kind\":"; s += String(e.kind);
    s += ",\"label\":\""; s += jsonEscStr(e.label);
    s += "\"}";
  }
  s += "\n  ]\n}\n";
  return s;
}

static void handleCaptiveRedirect() {
  server->sendHeader("Location", "http://192.168.4.1/", true);
  server->send(302, "text/plain", "");
}

void setStateChangedCallback(StateChangedCb cb) { onStateChanged = cb; }

bool begin() {
  if (active) return true;

  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  snprintf(apSsid, sizeof(apSsid), "SomfyBridge-%02X%02X", mac[4], mac[5]);
  generateApPassword(apPass, 8);

  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(apSsid, apPass);
  delay(150);

  dns = new DNSServer();
  dns->setErrorReplyCode(DNSReplyCode::NoError);
  dns->start(53, "*", IPAddress(192, 168, 4, 1));

  server = new WebServer(80);
  server->on("/", HTTP_GET, []() {
    server->send_P(200, "text/html; charset=utf-8", INDEX_HTML);
  });
  server->on("/generate_204", HTTP_GET, handleCaptiveRedirect);
  server->on("/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect);
  server->on("/connecttest.txt", HTTP_GET, handleCaptiveRedirect);
  server->on("/fwlink", HTTP_GET, handleCaptiveRedirect);

  server->on("/api/state", HTTP_GET, []() {
    server->send(200, "application/json", buildStateJson());
  });

  server->on("/api/backup", HTTP_GET, []() {
    server->sendHeader("Content-Disposition", "attachment; filename=\"somfy-bridge-backup.json\"");
    server->send(200, "application/json", buildBackupJson());
  });

  server->on("/api/wifi_scan", HTTP_GET, []() {
    int n = WiFi.scanNetworks(false, false);
    String out = "[";
    bool first = true;
    for (int i = 0; i < n; i++) {
      String ss = WiFi.SSID(i);
      if (!ss.length()) continue;
      bool dup = false;
      for (int j = 0; j < i; j++) {
        if (WiFi.SSID(j) == ss) { dup = true; break; }
      }
      if (dup) continue;
      if (!first) out += ',';
      first = false;
      out += "{\"ssid\":\""; out += jsonEscStr(ss.c_str());
      out += "\",\"rssi\":"; out += String(WiFi.RSSI(i));
      out += ",\"enc\":"; out += String((int)WiFi.encryptionType(i));
      out += '}';
    }
    out += "]";
    WiFi.scanDelete();
    server->send(200, "application/json", out);
  });

  server->on("/api/wifi", HTTP_POST, []() {
    String ssid = server->arg("ssid");
    String pass = server->arg("pass");
    bool ok = iohc_store::saveWifi(ssid.c_str(), pass.c_str());
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/key/extract", HTTP_POST, []() {
    String act = server->arg("action");
    if (act == "stop") iohc_rf::disarmKeyExtract();
    else iohc_rf::armKeyExtract(120000UL);
    if (onStateChanged) onStateChanged();
    server->send(200, "application/json", "{\"ok\":true}");
  });

  server->on("/api/key/generate", HTTP_POST, []() {
    if (!iohc_store::generateRandomKeyAndSrc()) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    if (onStateChanged) onStateChanged();
    char hex[8];
    char resp[48];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"src\":\"%s\"}",
             iohc_codec::toHexBuf(iohc_store::srcAddr, 3, hex, sizeof(hex)));
    server->send(200, "application/json", resp);
  });

  server->on("/api/key/set", HTTP_POST, []() {
    String k = server->arg("key");
    String s = server->arg("src");
    k.trim(); s.trim();
    bool ok = iohc_rf::setKeyHex(k.c_str(), s.length() ? s.c_str() : nullptr);
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/scan_paired", HTTP_POST, []() {
    if (!iohc_rf::hasKey()) {
      server->send(200, "application/json", "{\"ok\":false,\"count\":0}");
      return;
    }
    iohc_rf::DiscoveredDevice found[iohc_store::MAX_DEVICES];
    uint8_t n = iohc_rf::scanPairedDevices(found, iohc_store::MAX_DEVICES);
    bool ok = iohc_rf::saveDiscoveredDevices(found, n);
    iohc_rf::reloadFromStore();
    if (ok && iohc_rf::getBlindCount()) ok = iohc_rf::enqueueSceneAll("poll");
    if (onStateChanged) onStateChanged();
    char resp[40];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"count\":%u}", ok ? "true" : "false", (unsigned)n);
    server->send(200, "application/json", resp);
  });

  server->on("/api/pair_new", HTTP_POST, []() {
    if (!iohc_rf::hasKey()) {
      server->send(200, "application/json", "{\"ok\":false}");
      return;
    }
    iohc_rf::DiscoveredDevice d{};
    bool ok = iohc_rf::pairNewDevice(d);
    if (ok && iohc_rf::saveDiscoveredDevices(&d, 1)) {
      iohc_rf::reloadFromStore();
      if (onStateChanged) onStateChanged();
      char hex[8];
      char resp[48];
      snprintf(resp, sizeof(resp), "{\"ok\":true,\"dst\":\"%s\"}",
               iohc_codec::toHexBuf(d.dst, 3, hex, sizeof(hex)));
      server->send(200, "application/json", resp);
    } else {
      server->send(200, "application/json", "{\"ok\":false}");
    }
  });

  server->on("/api/dev/save", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    String lbl = server->arg("label");
    int kindVal = server->arg("kind").toInt();
    dstHex.trim(); lbl.trim();
    uint8_t dst[3];
    if (!iohc_codec::parseHex(dstHex.c_str(), dst, 3)) {
      server->send(200, "application/json", "{\"ok\":false}");
      return;
    }
    if (kindVal < 0 || kindVal > 2) kindVal = 0;
    bool ok = iohc_store::upsertDevice(dst, lbl.c_str(), (iohc_store::CoverKind)kindVal);
    iohc_rf::reloadFromStore();
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/delete", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    dstHex.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) && iohc_store::removeDevice(dst);
    iohc_rf::reloadFromStore();
    if (ok && onStateChanged) onStateChanged();
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/test", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    String cmd = server->arg("cmd");
    dstHex.trim(); cmd.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) &&
              iohc_rf::testCommandByDst(dst, cmd.c_str());
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/pos", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    int pos = server->arg("pos").toInt();
    dstHex.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) &&
              iohc_rf::testPosByDst(dst, constrain(pos, 0, 100));
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/dev/tilt", HTTP_POST, []() {
    String dstHex = server->arg("dst");
    int tilt = server->arg("tilt").toInt();
    dstHex.trim();
    uint8_t dst[3];
    bool ok = iohc_codec::parseHex(dstHex.c_str(), dst, 3) &&
              iohc_rf::testTiltByDst(dst, constrain(tilt, 0, 100));
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/all", HTTP_POST, []() {
    String cmd = server->arg("cmd");
    cmd.trim();
    bool ok = iohc_rf::enqueueSceneAll(cmd.c_str());
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/ota/url", HTTP_POST, []() {
    String url = server->arg("url");
    url.trim();
    bool ok = iohc_store::saveOtaUrl(url.c_str());
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/ota/auto", HTTP_POST, []() {
    String en = server->arg("enabled");
    bool ok = iohc_store::saveAutoOta(en == "1" || en == "true");
    server->send(200, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  server->on("/api/ota/online", HTTP_POST, []() {
    if (!iohc_store::wifiSsid[0] || !iohc_store::otaManifestUrl[0]) {
      server->send(200, "application/json", "{\"ok\":false}");
      return;
    }
    if (!iohc_store::setForceSetup(false) || !iohc_store::setForceOta(true, false)) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    rebootScheduled = true;
    rebootAtMs = millis() + 500UL;
    server->send(200, "application/json", "{\"ok\":true}");
  });

  server->on(
      "/api/ota/upload", HTTP_POST,
      []() {
        bool ok = !webOtaFailed && webOtaBytes >= 65536UL;
        if (ok) {
          rebootScheduled = true;
          rebootAtMs = millis() + 600UL;
          server->send(200, "application/json", "{\"ok\":true}");
        } else {
          char resp[96];
          snprintf(resp, sizeof(resp), "{\"ok\":false,\"err\":\"%s\"}",
                   webOtaErr[0] ? webOtaErr : "upload_failed");
          server->send(200, "application/json", resp);
        }
      },
      []() {
        HTTPUpload &up = server->upload();
        if (esp_task_wdt_status(nullptr) == ESP_OK) esp_task_wdt_reset();
        if (up.status == UPLOAD_FILE_START) {
          webOtaActive = false;
          webOtaFailed = false;
          webOtaBytes = 0;
          webOtaErr[0] = '\0';
          webOtaPart = esp_ota_get_next_update_partition(nullptr);
          if (!webOtaPart) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "no_ota_partition");
            return;
          }
          esp_err_t err = esp_ota_begin(webOtaPart, OTA_WITH_SEQUENTIAL_WRITES, &webOtaHandle);
          if (err != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "ota_begin_0x%x", (unsigned)err);
            return;
          }
          webOtaActive = true;
          Serial.printf("[WEB OTA] Upload started -> '%s'\n", webOtaPart->label);
        } else if (up.status == UPLOAD_FILE_WRITE) {
          if (!webOtaActive || webOtaFailed) return;
          if (webOtaBytes == 0 && up.currentSize > 0 && up.buf[0] != 0xE9) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "invalid_esp32_bin");
            esp_ota_abort(webOtaHandle);
            webOtaActive = false;
            return;
          }
          esp_err_t err = esp_ota_write(webOtaHandle, up.buf, up.currentSize);
          if (err != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "ota_write_0x%x", (unsigned)err);
            esp_ota_abort(webOtaHandle);
            webOtaActive = false;
            return;
          }
          webOtaBytes += up.currentSize;
        } else if (up.status == UPLOAD_FILE_END) {
          if (!webOtaActive || webOtaFailed) return;
          esp_err_t eerr = esp_ota_end(webOtaHandle);
          webOtaActive = false;
          if (eerr != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "ota_end_0x%x", (unsigned)eerr);
            return;
          }
          if (!iohc_store::setForceSetup(false)) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "nvs_write_failed");
            return;
          }
          esp_err_t serr = esp_ota_set_boot_partition(webOtaPart);
          if (serr != ESP_OK) {
            webOtaFailed = true;
            snprintf(webOtaErr, sizeof(webOtaErr), "set_boot_0x%x", (unsigned)serr);
            return;
          }
          Serial.printf("[WEB OTA] Flashed %lu B OK -> rebooting!\n", (unsigned long)webOtaBytes);
        } else if (up.status == UPLOAD_FILE_ABORTED) {
          if (webOtaActive) {
            esp_ota_abort(webOtaHandle);
            webOtaActive = false;
          }
          webOtaFailed = true;
          snprintf(webOtaErr, sizeof(webOtaErr), "aborted");
        }
      });

  server->on("/api/finish", HTTP_POST, []() {
    if (!iohc_store::setForceSetup(false)) {
      server->send(200, "application/json", "{\"ok\":false,\"err\":\"nvs_write_failed\"}");
      return;
    }
    rebootScheduled = true;
    rebootAtMs = millis() + 500UL;
    server->send(200, "application/json", "{\"ok\":true}");
  });

  server->onNotFound(handleCaptiveRedirect);
  server->begin();
  active = true;
  Serial.printf("[SETUP] WPA2 Captive Portal AP '%s' (pass=%s) at http://192.168.4.1/\n", apSsid, apPass);
  return true;
}

bool isActive() { return active; }

void getApSsid(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", apSsid);
}

void getApPass(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "%s", apPass);
}

void getWifiQrPayload(char *out, size_t outSize) {
  if (!out || outSize == 0) return;
  snprintf(out, outSize, "WIFI:T:WPA;S:%s;P:%s;;", apSsid, apPass);
}

void loop() {
  if (!active) return;
  if (dns) dns->processNextRequest();
  if (server) server->handleClient();
  if (rebootScheduled && (int32_t)(millis() - rebootAtMs) >= 0) {
    ESP.restart();
  }
}

}  // namespace setup_portal
