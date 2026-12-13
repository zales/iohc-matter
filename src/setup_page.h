#pragma once

#include "firmware_version.h"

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
fieldset{min-width:0;margin:0;border:0;padding:0}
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
    <div class="hint">For a fresh installation only, generate one key for all your motors. Keep an existing working key. Changing it can disconnect your motors.</div>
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
  <div class="hint">Use <b>Find Paired</b> for motors on your current key. To pair with a remote, hold its <b>PROG</b> button until the motor jogs, then select <b>Pair with Remote</b>.</div>
  <fieldset id="discovery" disabled>
    <div class="row">
      <button onclick="scanPaired()">Find Paired</button>
      <button class="sec" onclick="pairNew()">Pair with Remote</button>
    </div>
    <details>
      <summary>No remote? Try direct discovery · Experimental</summary>
      <div class="hint">Only for your own motors with travel limits already set and no controller assigned. A reply cannot confirm either condition. Searching does not pair, move or save motors.</div>
      <button class="sec" onclick="discoverMotors()">Find Motors Without Remote</button>
      <div id="candidates" class="list"></div>
    </details>
  </fieldset>
  <div id="discoveryHint" class="hint"></div>
  <div id="mDev" class="msg" role="status"></div>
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
      <select id="mKind" aria-label="Covering type"></select>
      <select id="mPower" aria-label="Receiver power"></select>
      <button class="fix" onclick="addManual()">Add</button>
    </div>
  </details>
</div>

<div class="card">
  <h2><span>4. Firmware Updates (HTTP OTA / .bin)</span><span id="bFw" class="badge b-ok">)rawliteral" "v" FW_SEMVER R"rawliteral(</span></h2>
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
let discoveryBusy=false, expiryTimer;
const kinds=['Lift + Tilt','Lift only','Exterior shade','Horizontal awning','Curtain track'];
const powerModes=['Mains','Battery / solar'];
const options=(names,selected)=>names.map((name,i)=>`<option value="${i}"${selected===i?' selected':''}>${name}</option>`).join('');
$('mKind').innerHTML=options(kinds,0);
$('mPower').innerHTML=options(powerModes,0);
function updateDiscovery(){
  const hint=!st?.rf_ready?'Waiting for the radio.':!st.has_key?'Configure the 2W key in step 2 first.':
    st.extract_state && st.extract_state!=='idle'?'Stop listening for key transfers before searching.':'';
  $('discoveryHint').textContent=hint;
  $('discovery').disabled=discoveryBusy || !!hint;
}
function clearCandidates(){
  clearTimeout(expiryTimer);
  $('candidates').replaceChildren();
}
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

  $('kRf').textContent=st.rf_ready ? `TX ${st.tx} / RX ${st.rx}`+(st.last_rssi<-1?` (${Math.round(st.last_rssi)} dBm)`:'') : 'Unavailable · retrying';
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
  updateDiscovery();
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
    box.innerHTML='<div class="hint">No motors saved yet. Choose a discovery method above.</div>';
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
        <div><div class="iname">${esc(d.label)}</div><div class="mono">ID ${esc(d.dst)} • ${kinds[d.kind]||'Covering'}${d.low_power?' • Battery / solar':''}${d.battery?' • Charge: '+['','low','normal','full'][d.battery]:''}</div></div>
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
          <input id="dl_${i}" value="${esc(d.label)}" placeholder="e.g. Living Room Blind" onfocus="editingDst='${d.dst}'">
          <select id="dk_${i}" aria-label="Covering type" onfocus="editingDst='${d.dst}'">${options(kinds,d.kind)}</select>
        </div>
        <div class="row" style="margin-top:6px">
          <select id="dp_${i}" aria-label="Receiver power" onfocus="editingDst='${d.dst}'">${options(powerModes,d.low_power?1:0)}</select>
          <button class="sm" onclick="saveDev('${d.dst}',${i})">Save</button>
          <button class="sec sm" onclick="editingDst=null;refresh()">Cancel</button>
        </div>
        <div class="row" style="margin-top:6px">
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
async function discoveryRequest(url,message,params){
  discoveryBusy=true;
  updateDiscovery();
  clearCandidates();
  show('mDev',message);
  try{
    return await post(url,params);
  }catch(e){
    return {ok:false,err:'connection'};
  }finally{
    discoveryBusy=false;
    updateDiscovery();
    refresh();
  }
}
function discoveryError(err){
  const messages={
    unavailable:'Radio unavailable. Wait for recovery before searching.',
    no_system_key:'Configure the 2W key in step 2 first.',
    busy:'Stop listening for a key transfer before searching.',
    full:'All 16 motor slots are in use. No pairing attempted.',
    stale:'Selection expired or already saved. Search again.',
    not_found:'No matching new motor replied. No other motor was paired.',
    invalid_reply:'The motor sent an incomplete or unexpected reply. Check radio range.',
    unsupported:'Only unsupported devices replied. No motor was added.',
    no_handshake:'Motor found but pairing did not start. Check its pairing mode and range.',
    refused:'The motor refused pairing. Check the installation and controller instructions.',
    not_confirmed:'Pairing confirmation missing. Use Find Paired before trying again.',
    unverified:'Pairing acknowledged but status not verified. Try Find Paired before pairing again.',
    save_failed:'Could not save all motors. Check the 16-motor limit and storage, then use Find Paired.',
    connection:'Connection lost. Reconnect and check the motor list before retrying.',
    pair_failed:'Pairing not confirmed. Try Find Paired before pairing again.'
  };
  show('mDev',messages[err]||'Search failed. Check radio and key status.');
}
async function scanPaired(){
  const r=await discoveryRequest('/api/scan_paired','Searching (~9 s), then checking each paired motor…');
  if(!r.ok) return discoveryError(r.err);
  show('mDev',`Found ${r.count} paired device(s).`);
}
async function pairNew(){
  const r=await discoveryRequest('/api/pair_new','Searching and verifying a motor in pairing mode (allow 30 s)…');
  if(!r.ok) return discoveryError(r.err);
  showPairResult(r);
}
function showPairResult(r){
  show('mDev',`Motor ${r.dst} paired and verified. `+(r.config_warning?'Optional configuration was not confirmed. Check controls before use.':'Name it below.'));
}
async function discoverMotors(){
  const r=await discoveryRequest('/api/motors/discover','Searching for mains and battery motors (~9 s)…');
  if(!r.ok) return discoveryError(r.err);
  if(!r.motors.length) return show('mDev','No new covering responded. Check the model’s installation guide. Do not reset a working motor.');
  show('mDev','Select only a motor you can identify. Signal strength alone is not enough. Results expire in 60 seconds.');
  const types={1:'Venetian blind',2:'Roller shutter',3:'Vertical awning',10:'Interior blind',16:'Horizontal awning',17:'Exterior Venetian blind',18:'Louvre blind',19:'Curtain track'};
  for(const d of r.motors){
    const el=document.createElement('div');
    el.className='item item-top';
    const text=document.createElement('span');
    text.className='mono';
    text.textContent=`${types[d.type]||'Covering'} · ${d.dst} · ${d.rssi} dBm${d.low_power?' · Battery / solar':''}`;
    const button=document.createElement('button');
    button.textContent='Pair';
    button.onclick=()=>pairSelected(d.dst);
    el.append(text,button);
    $('candidates').appendChild(el);
  }
  expiryTimer=setTimeout(()=>{clearCandidates();show('mDev','Results expired. Search again.');},60000);
}
async function pairSelected(dst){
  if(!confirm(`Pair ${dst} with the current bridge key? Only continue if this is your motor, its limits are set and it has no assigned controller.`)) return;
  const r=await discoveryRequest('/api/motors/pair',`Checking ${dst} again, pairing and verifying status (allow 30 s)…`,{dst});
  if(!r.ok) return discoveryError(r.err);
  showPairResult(r);
}
async function saveDev(dst,i){
  const label=$('dl_'+i).value.trim(), kind=$('dk_'+i).value;
  const r=await post('/api/dev/save',{dst,label,kind,low_power:$('dp_'+i).value});
  if(r.ok) editingDst=null;
  show('mDev',r.ok?`Saved: ${label}`:'Device could not be saved.');
  refresh();
}
async function addManual(){
  const dst=$('mDst').value.trim(), label=$('mLbl').value.trim(), kind=$('mKind').value;
  const r=await post('/api/dev/save',{dst,label,kind,low_power:$('mPower').value});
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
setInterval(()=>{if(!editingDst && !discoveryBusy) refresh();},3500);
</script>
</body>
</html>
)rawliteral";
