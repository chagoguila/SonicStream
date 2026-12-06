#pragma once
#include <Arduino.h>

const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="es"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0b0f17">
<title>SonicStream · Panel de control</title>
<style>
:root{--bg:#0b0f17;--bg2:#141a26;--card:rgba(255,255,255,.04);--bd:rgba(255,255,255,.08);--tx:#e5e7eb;--mut:#8b95a7;--pri:#7c5cff;--pri2:#22d3ee;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444;--r:16px}
*{box-sizing:border-box;margin:0}
html{-webkit-text-size-adjust:100%}
body{font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;background:radial-gradient(1200px 600px at 10% -10%,rgba(124,92,255,.18),transparent 60%),radial-gradient(900px 500px at 110% 10%,rgba(34,211,238,.12),transparent 60%),var(--bg);background-attachment:fixed;color:var(--tx);min-height:100vh;line-height:1.45}
header{position:sticky;top:0;z-index:20;backdrop-filter:blur(14px);-webkit-backdrop-filter:blur(14px);background:rgba(11,15,23,.75);border-bottom:1px solid var(--bd)}
.hd{max-width:1180px;margin:auto;display:flex;align-items:center;gap:12px;padding:12px 18px;padding-top:max(12px,env(safe-area-inset-top))}
.logo{width:38px;height:38px;border-radius:11px;background:linear-gradient(135deg,var(--pri),var(--pri2));display:grid;place-items:center;box-shadow:0 6px 20px rgba(124,92,255,.35);flex:none}
.brand b{font-size:1.05rem;letter-spacing:.2px}.brand small{display:block;color:var(--mut);font-size:.75rem}
.conn{margin-left:auto;display:flex;align-items:center;gap:8px;font-size:.8rem;color:var(--mut);padding:6px 12px;border:1px solid var(--bd);border-radius:999px}
.dot{width:8px;height:8px;border-radius:50%;background:var(--mut);flex:none;display:inline-block}
.dot.on{background:var(--ok);box-shadow:0 0 0 4px rgba(34,197,94,.15)}
.dot.off{background:var(--err);box-shadow:0 0 0 4px rgba(239,68,68,.15)}
main{max-width:1180px;margin:auto;padding:20px 18px 30px;display:grid;gap:18px}
.stats{display:grid;grid-template-columns:repeat(4,1fr);gap:14px}
.stat{background:var(--card);border:1px solid var(--bd);border-radius:var(--r);padding:14px 16px;min-width:0}
.stat span{font-size:.7rem;text-transform:uppercase;letter-spacing:.08em;color:var(--mut)}
.stat b{display:block;font-size:1.25rem;margin-top:4px;font-weight:650;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:18px}
.card{background:var(--card);border:1px solid var(--bd);border-radius:var(--r);padding:20px;min-width:0}
.card.full{grid-column:1/-1}
.ch{display:flex;align-items:center;gap:10px;margin-bottom:16px;flex-wrap:wrap}
.ch h2{font-size:1rem;font-weight:650;display:flex;align-items:center;gap:8px}
.ch .sp{flex:1}
.ic{width:18px;height:18px;stroke:currentColor;fill:none;stroke-width:2;stroke-linecap:round;stroke-linejoin:round;flex:none}
.ch h2 .ic{color:var(--pri2)}
.l{display:block;font-size:.78rem;color:var(--mut);margin:0 0 6px}
.row{display:flex;gap:10px;align-items:center;flex-wrap:wrap}
.nw{flex-wrap:nowrap}
.f{display:grid;gap:10px;align-content:start}
.f2{display:grid;grid-template-columns:1fr 1fr;gap:14px}
.k2{display:grid;grid-template-columns:1fr 1fr;gap:10px}
input[type=text],input[type=password],input[type=number],select{width:100%;min-width:0;padding:10px 12px;border-radius:10px;border:1px solid var(--bd);background:rgba(0,0,0,.25);color:var(--tx);font:inherit;font-size:.92rem;outline:none;transition:border-color .15s,box-shadow .15s}
input:focus,select:focus{border-color:var(--pri);box-shadow:0 0 0 3px rgba(124,92,255,.25)}
select option{background:var(--bg2)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;padding:10px 16px;border-radius:10px;border:1px solid var(--bd);background:rgba(255,255,255,.06);color:var(--tx);font:inherit;font-size:.88rem;font-weight:600;cursor:pointer;transition:transform .08s,background .15s;white-space:nowrap;-webkit-tap-highlight-color:transparent}
.btn:hover{background:rgba(255,255,255,.11)}
.btn:active{transform:scale(.97)}
.btn.p{background:linear-gradient(135deg,var(--pri),#5b8cff);border-color:transparent;color:#fff}
.btn.d{background:rgba(239,68,68,.12);border-color:rgba(239,68,68,.4);color:#fca5a5}
.btn.d:hover{background:rgba(239,68,68,.22)}
.btn.sm{padding:7px 10px;font-size:.8rem}
.btn:disabled{opacity:.5;pointer-events:none}
.seg{display:inline-flex;background:rgba(0,0,0,.3);border:1px solid var(--bd);border-radius:12px;padding:4px;gap:4px}
.seg button{border:0;background:transparent;color:var(--mut);padding:8px 16px;border-radius:9px;font:inherit;font-weight:600;font-size:.85rem;cursor:pointer;-webkit-tap-highlight-color:transparent}
.seg button.a{background:linear-gradient(135deg,var(--pri),#5b8cff);color:#fff;box-shadow:0 4px 14px rgba(124,92,255,.35)}
input[type=range]{-webkit-appearance:none;appearance:none;width:100%;height:6px;border-radius:99px;background:linear-gradient(90deg,var(--pri) var(--v,50%),rgba(255,255,255,.12) var(--v,50%));outline:none;margin:10px 0}
input[type=range]::-webkit-slider-thumb{-webkit-appearance:none;width:22px;height:22px;border-radius:50%;background:#fff;border:4px solid var(--pri);cursor:pointer;box-shadow:0 2px 8px rgba(0,0,0,.4)}
input[type=range]::-moz-range-thumb{width:14px;height:14px;border-radius:50%;background:#fff;border:4px solid var(--pri);cursor:pointer}
.vol{display:flex;align-items:center;gap:14px}
.vol b{font-size:1.6rem;min-width:72px;text-align:right;font-variant-numeric:tabular-nums}
hr{border:0;border-top:1px solid var(--bd);margin:18px 0}
.sw{position:relative;width:46px;height:26px;flex:none;display:inline-block}
.sw input{opacity:0;width:0;height:0}
.sw i{position:absolute;inset:0;background:rgba(255,255,255,.14);border-radius:99px;cursor:pointer;transition:.2s}
.sw i:before{content:"";position:absolute;width:20px;height:20px;left:3px;top:3px;background:#fff;border-radius:50%;transition:.2s}
.sw input:checked+i{background:var(--ok)}
.sw input:checked+i:before{transform:translateX(20px)}
.eq{display:grid;gap:6px;transition:opacity .2s}
.eqr{display:grid;grid-template-columns:62px 1fr 56px;align-items:center;gap:12px;font-size:.85rem}
.eqr span{color:var(--mut)}
.eqr b{text-align:right;font-variant-numeric:tabular-nums;font-weight:600}
.eq.dis{opacity:.4}
.slaves{display:grid;grid-template-columns:repeat(auto-fill,minmax(270px,1fr));gap:14px}
.sl{border:1px solid var(--bd);border-radius:14px;padding:14px;background:rgba(0,0,0,.18);display:grid;gap:12px}
.slh{display:flex;align-items:center;gap:10px;min-width:0}
.slh>div{min-width:0}
.slh b{display:block;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.mac{font-family:ui-monospace,Menlo,Consolas,monospace;font-size:.72rem;color:var(--mut)}
.st{margin-left:auto;font-size:.7rem;font-weight:600;padding:3px 9px;border-radius:99px;flex:none}
.st.on{background:rgba(34,197,94,.14);color:#86efac}
.st.off{background:rgba(239,68,68,.14);color:#fca5a5}
.empty{text-align:center;color:var(--mut);padding:30px 10px;border:1px dashed var(--bd);border-radius:14px;grid-column:1/-1}
.hint{font-size:.78rem;color:var(--mut);margin-top:8px}
footer{text-align:center;color:var(--mut);font-size:.75rem;padding:0 0 30px}
#toasts{position:fixed;left:50%;bottom:max(20px,env(safe-area-inset-bottom));transform:translateX(-50%);display:grid;gap:8px;z-index:50;width:min(92vw,380px);pointer-events:none}
.toast{background:#1b2232;border:1px solid var(--bd);border-left:4px solid var(--ok);padding:12px 14px;border-radius:12px;font-size:.88rem;box-shadow:0 10px 30px rgba(0,0,0,.45);animation:tin .25s ease}
.toast.e{border-left-color:var(--err)}.toast.w{border-left-color:var(--warn)}
@keyframes tin{from{opacity:0;transform:translateY(10px)}}
.mb{position:fixed;inset:0;background:rgba(0,0,0,.6);backdrop-filter:blur(4px);-webkit-backdrop-filter:blur(4px);display:none;align-items:center;justify-content:center;z-index:60;padding:20px}
.mb.show{display:flex}
.md{background:var(--bg2);border:1px solid var(--bd);border-radius:18px;padding:22px;width:min(100%,420px);animation:tin .2s ease}
.md h3{font-size:1.05rem;margin-bottom:8px}.md p{color:var(--mut);font-size:.9rem;margin-bottom:18px}
.md .row{justify-content:flex-end}
@media(max-width:900px){.grid{grid-template-columns:1fr}.stats{grid-template-columns:repeat(2,1fr)}}
@media(max-width:560px){main{padding:14px 12px 24px;gap:14px}.card{padding:16px}.f2{grid-template-columns:1fr}.stat b{font-size:1.05rem}.conn span{display:none}
.tb{width:100%;display:grid;grid-template-columns:1fr 1fr;gap:8px}.tb .btn{width:100%}.tb .btn.d{grid-column:1/-1}
.seg{width:100%}.seg button{flex:1;padding:9px 8px}.md .row .btn{flex:1}}
</style></head>
<body>
<header><div class="hd">
 <div class="logo"><svg class="ic" viewBox="0 0 24 24" style="color:#fff"><path d="M3 10v4M7 6v12M11 3v18M15 7v10M19 10v4"/></svg></div>
 <div class="brand"><b>SonicStream</b><small>Master · v5.2</small></div>
 <div class="conn"><i class="dot" id="cDot"></i><span id="cTxt">Conectando…</span></div>
</div></header>
<main>
 <section class="stats">
  <div class="stat"><span>Perfil activo</span><b id="sProf">—</b></div>
  <div class="stat"><span>Protocolo · Códec</span><b id="sProto">—</b></div>
  <div class="stat"><span>Red WiFi</span><b id="sWifi">—</b></div>
  <div class="stat"><span>Esclavos online</span><b id="sSl">—</b></div>
 </section>
 <div class="grid">
  <section class="card full">
   <div class="ch"><h2><svg class="ic" viewBox="0 0 24 24"><polygon points="13 2 3 14 12 14 11 22 21 10 12 10 13 2"/></svg>Modo rápido (Perfiles)</h2><span class="sp"></span><small style="color:var(--mut)">También seleccionable con el botón físico del Master</small></div>
   <div class="f2">
    <button class="btn" id="btnMusic" style="padding:14px;justify-content:flex-start;text-align:left" onclick="setProfile('music')">
     <div><b style="display:block;font-size:.98rem">🎵 Modo Música (Alta Fidelidad)</b><span style="font-size:.78rem;color:var(--mut);font-weight:400">TCP · WiFi Doméstico (STA) · aptX (352 kbps) · Buffer seguro</span></div>
    </button>
    <button class="btn" id="btnVideo" style="padding:14px;justify-content:flex-start;text-align:left" onclick="setProfile('video')">
     <div><b style="display:block;font-size:.98rem">🎬 Modo Video (Baja Latencia)</b><span style="font-size:.78rem;color:var(--mut);font-weight:400">UDP · Punto de Acceso (AP) · SBC-XQ (Bitpool 42) · 30 ms</span></div>
    </button>
   </div>
  </section>
  <section class="card">
   <div class="ch"><h2><svg class="ic" viewBox="0 0 24 24"><path d="M11 5 6 9H2v6h4l5 4V5z"/><path d="M15.5 8.5a5 5 0 0 1 0 7M19 5a10 10 0 0 1 0 14"/></svg>Audio</h2></div>
   <span class="l">Volumen general</span>
   <div class="vol"><input type="range" id="vol" min="0" max="100" value="80"><b id="volV">80%</b></div>
   <hr>
   <div class="f2">
    <div>
     <span class="l">Protocolo de transmisión</span>
     <div class="seg" id="segProto"><button data-v="udp">UDP · rápido</button><button data-v="tcp">TCP · estable</button></div>
    </div>
    <div>
     <span class="l">Códec de audio</span>
     <div class="seg" id="segCodec"><button data-v="sbc">SBC-XQ</button><button data-v="aptx">aptX</button></div>
    </div>
   </div>
   <div style="margin-top:12px">
    <span class="l">Calidad / Bitrate SBC-XQ (Bitpool — cambio en vivo sin reiniciar)</span>
    <div class="seg" id="segBp" style="width:100%">
     <button data-v="32" style="flex:1">32 · 209k</button>
     <button data-v="42" style="flex:1">42 · 264k</button>
     <button data-v="53" style="flex:1">53 · 325k</button>
     <button data-v="64" style="flex:1">64 · 386k</button>
    </div>
   </div>
   <div style="margin-top:12px">
    <span class="l">Redundancia UDP (FEC — doble envío de paquetes en vivo)</span>
    <div class="seg" id="segFec" style="width:100%">
     <button data-v="off" style="flex:1">OFF · Liviano (2+ esclavos)</button>
     <button data-v="on" style="flex:1">ON · Doble envío</button>
    </div>
    </div>
   </div>
   <hr>
   <div class="f2">
    <div><span class="l">Retardo UDP (ms)</span><div class="row nw"><input type="number" id="dUdp" min="0" max="5000"><button class="btn" onclick="setDelay('udp')">Aplicar</button></div></div>
    <div><span class="l">Retardo TCP (ms)</span><div class="row nw"><input type="number" id="dTcp" min="0" max="5000"><button class="btn" onclick="setDelay('tcp')">Aplicar</button></div></div>
   </div>
  </section>
  <section class="card">
   <div class="ch"><h2><svg class="ic" viewBox="0 0 24 24"><path d="M4 21v-7M4 10V3M12 21v-9M12 8V3M20 21v-5M20 12V3M1 14h6M9 8h6M17 16h6"/></svg>Ecualizador</h2><span class="sp"></span><label class="sw" title="Activar / desactivar"><input type="checkbox" id="eqOn"><i></i></label></div>
   <div class="eq" id="eq"></div>
   <div class="row" style="margin-top:14px"><button class="btn sm" onclick="resetEQ()">Restablecer plano</button></div>
  </section>
  <section class="card full">
   <div class="ch"><h2><svg class="ic" viewBox="0 0 24 24"><rect x="4" y="2" width="16" height="20" rx="2"/><circle cx="12" cy="14" r="4"/><path d="M12 6h.01"/></svg>Esclavos</h2><span class="sp"></span>
    <div class="tb row">
     <button class="btn" onclick="loadSlaves(true)"><svg class="ic" viewBox="0 0 24 24"><path d="M23 4v6h-6M1 20v-6h6"/><path d="M3.5 9a9 9 0 0 1 14.9-3.4L23 10M1 14l4.6 4.4A9 9 0 0 0 20.5 15"/></svg>Actualizar</button>
     <button class="btn p" id="bSave" onclick="saveSlaves()"><svg class="ic" viewBox="0 0 24 24"><path d="M20 6 9 17l-5-5"/></svg>Guardar cambios</button>
     <button class="btn d" onclick="rebootSlaves()"><svg class="ic" viewBox="0 0 24 24"><path d="M18.4 6.6a9 9 0 1 1-12.8 0M12 2v10"/></svg>Reiniciar esclavos</button>
    </div></div>
   <div class="slaves" id="slaves"><div class="empty">Buscando esclavos…</div></div>
  </section>
  <section class="card full">
   <div class="ch"><h2><svg class="ic" viewBox="0 0 24 24"><path d="M5 12.6a11 11 0 0 1 14 0M1.4 9a16 16 0 0 1 21.2 0M8.5 16.1a6 6 0 0 1 7 0M12 20h.01"/></svg>Red WiFi</h2><span class="sp"></span>
    <div class="seg" id="segWifi"><button data-v="ap">Punto de acceso</button><button data-v="sta">WiFi doméstico</button></div></div>
   <div class="f2">
    <div class="f"><span class="l">Punto de acceso propio (AP)</span>
     <input type="text" id="apSsid" placeholder="Nombre de red (SSID)" maxlength="31">
     <input type="password" id="apPass" placeholder="Contraseña (8–31 caracteres, vacío = sin cambios)" maxlength="31">
     <div class="row"><button class="btn p" onclick="saveAP()">Guardar AP</button></div></div>
    <div class="f"><span class="l">WiFi doméstico (modo estación)</span>
     <input type="text" id="homeSsid" placeholder="Nombre de red (SSID)" maxlength="31">
     <input type="password" id="homePass" placeholder="Contraseña (vacío = sin cambios)" maxlength="31">
     <div class="row"><button class="btn p" onclick="saveHome()">Guardar WiFi</button><button class="btn" onclick="bcastWifi()">Enviar a esclavos</button></div></div>
   </div>
  </section>
 </div>
</main>
<footer>SonicStream v5.2 · Streaming de audio SBC-XQ / aptX multi-room</footer>
<div id="toasts"></div>
<div class="mb" id="mb"><div class="md"><h3 id="mT"></h3><p id="mP"></p><div class="row"><button class="btn" id="mN">Cancelar</button><button class="btn p" id="mY">Confirmar</button></div></div></div>
<script>
const $=i=>document.getElementById(i);
const FL=['60 Hz','230 Hz','910 Hz','3.6 kHz','14 kHz'];
const ROLES=[['left','Izquierdo'],['right','Derecho'],['stereo','Estéreo'],['unassigned','Sin asignar']];
const RV={0:'unassigned',1:'left',2:'right',3:'stereo'};
let slaves=[],first=true,info={},vt;
function api(u,m,b){return fetch(u,{method:m||'GET',headers:b?{'Content-Type':'application/json'}:{},body:b?JSON.stringify(b):null}).then(r=>{if(!r.ok)throw new Error(r.status);return r;});}
function toast(t,k){const d=document.createElement('div');d.className='toast '+(k||'');d.textContent=t;$('toasts').appendChild(d);setTimeout(()=>d.remove(),3500);}
function ask(t,p,danger,yes){return new Promise(res=>{$('mT').textContent=t;$('mP').textContent=p;const y=$('mY');y.className='btn '+(danger?'d':'p');y.textContent=yes||'Confirmar';$('mb').classList.add('show');const done=v=>{$('mb').classList.remove('show');y.onclick=$('mN').onclick=null;res(v);};y.onclick=()=>done(true);$('mN').onclick=()=>done(false);});}
function fill(r){r.style.setProperty('--v',((r.value-r.min)/(r.max-r.min)*100)+'%');}
function esc(s){return String(s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function conn(ok){$('cDot').className='dot '+(ok?'on':'off');$('cTxt').textContent=ok?'Conectado':'Sin conexión';}
function seg(id,v){document.querySelectorAll('#'+id+' button').forEach(b=>b.classList.toggle('a',b.dataset.v===String(v)));}
function k(m){return m.replace(/:/g,'');}

/* ---------- Estado del sistema ---------- */
function loadInfo(){return api('/api/system/info').then(r=>r.json()).then(d=>{info=d;conn(true);
 const isMusic=d.protocol==='TCP'&&d.codec==='APTX';
 const isVideo=d.protocol==='UDP'&&d.codec==='SBC';
 $('sProf').textContent=isMusic?'🎵 Música':(isVideo?'🎬 Video':'Personalizado');
 $('btnMusic').className='btn'+(isMusic?' p':'');
 $('btnVideo').className='btn'+(isVideo?' p':'');
 $('sProto').textContent=d.protocol+' · '+(d.codec==='APTX'?'aptX':'SBC-XQ ('+(d.sbc_bitpool||42)+')');
 $('sWifi').textContent=(d.wifi_mode==='AP'?(d.wifi_fallback?'AP (respaldo)':'AP'):'STA')+' · '+d.ip;
 seg('segProto',d.protocol.toLowerCase());seg('segCodec',(d.codec||'SBC').toLowerCase());seg('segWifi',d.wifi_mode.toLowerCase());
 seg('segBp',d.sbc_bitpool||42);seg('segFec',d.fec_enabled?'on':'off');
 $('eqOn').checked=!!d.eq_enabled;$('eq').classList.toggle('dis',!d.eq_enabled);
 if(first){first=false;$('apSsid').value=d.ap_ssid;$('homeSsid').value=d.home_ssid;
  $('dUdp').value=d.delay_udp;$('dTcp').value=d.delay_tcp;$('vol').value=d.volume;volLbl();
  if(d.eq_gains)d.eq_gains.forEach((g,i)=>{$('eq'+i).value=g;eqLbl(i);});
  if(d.wifi_fallback)toast('Modo AP de respaldo activo (WiFi doméstico no configurado o no disponible)','w');}
}).catch(()=>conn(false));}

/* ---------- Perfiles y Audio ---------- */
function setProfile(p){
 const t=p==='music'?'Activar Modo Música 🎵':'Activar Modo Video 🎬';
 const desc=p==='music'?'Configura TCP + WiFi Doméstico (STA) + aptX y mayor buffer para máxima calidad y estabilidad musical.':'Configura UDP + Punto de Acceso (AP) + SBC-XQ (Bitpool 42) y baja latencia (30 ms) para sincronía de video.';
 ask(t,desc+' El master y los esclavos se reiniciarán.',false,'Activar').then(ok=>{
  if(ok)api('/api/system/profile?val='+p,'POST').then(()=>toast('Aplicando perfil '+p.toUpperCase()+'… reiniciando sistema','w')).catch(()=>toast('Error al cambiar perfil','e'));});}
function volLbl(){const r=$('vol');$('volV').textContent=r.value+'%';fill(r);}
$('vol').oninput=()=>{volLbl();clearTimeout(vt);vt=setTimeout(()=>api('/api/system/volume?val='+$('vol').value,'POST').catch(()=>toast('No se pudo cambiar el volumen','e')),150);};
document.querySelectorAll('#segProto button').forEach(b=>b.onclick=()=>{const v=b.dataset.v;
 if(info.protocol&&info.protocol.toLowerCase()===v)return;
 ask('Cambiar a '+v.toUpperCase(),'El master y todos los esclavos se reiniciarán para aplicar el nuevo protocolo.',false,'Cambiar').then(ok=>{
  if(ok)api('/api/system/mode?val='+v,'POST').then(()=>toast('Cambiando protocolo… el sistema se reiniciará','w')).catch(()=>toast('Error al cambiar protocolo','e'));});});
document.querySelectorAll('#segCodec button').forEach(b=>b.onclick=()=>{const v=b.dataset.v;
 if(info.codec&&info.codec.toLowerCase()===v)return;
 const lbl=v==='aptx'?'aptX (352 kbps · alta fidelidad)':'SBC-XQ (Bitpool '+(info.sbc_bitpool||42)+')';
 ask('Cambiar códec a '+lbl,'El master y todos los esclavos sincronizarán el nuevo códec y se reiniciarán.',false,'Cambiar códec').then(ok=>{
  if(ok)api('/api/system/codec?val='+v,'POST').then(()=>toast('Cambiando códec a '+v.toUpperCase()+'… reiniciando','w')).catch(()=>toast('Error al cambiar códec','e'));});});
document.querySelectorAll('#segBp button').forEach(b=>b.onclick=()=>{const v=b.dataset.v;
 api('/api/system/bitpool?val='+v,'POST').then(()=>{info.sbc_bitpool=parseInt(v);seg('segBp',v);toast('Bitpool SBC-XQ ajustado a '+v);loadInfo();}).catch(()=>toast('Error al ajustar bitpool','e'));});
document.querySelectorAll('#segFec button').forEach(b=>b.onclick=()=>{const v=b.dataset.v;
 api('/api/system/fec?val='+v,'POST').then(()=>{info.fec_enabled=(v==='on');seg('segFec',v);toast('Redundancia UDP (FEC) '+(v==='on'?'activada':'desactivada'));}).catch(()=>toast('Error al cambiar FEC','e'));});
function setDelay(m){const v=parseInt($(m=='udp'?'dUdp':'dTcp').value);
 if(isNaN(v)||v<0||v>5000){toast('Valor de retardo inválido (0–5000 ms)','w');return;}
 api('/api/system/delay?mode='+m+'&val='+v,'POST').then(()=>toast('Retardo '+m.toUpperCase()+' = '+v+' ms')).catch(()=>toast('Error al guardar retardo','e'));}

/* ---------- Ecualizador ---------- */
$('eq').innerHTML=FL.map((l,i)=>`<div class="eqr"><span>${l}</span><input type="range" id="eq${i}" min="-12" max="12" step="1" value="0"><b id="eq${i}v">0 dB</b></div>`).join('');
for(let i=0;i<5;i++){const r=$('eq'+i);fill(r);r.oninput=()=>eqLbl(i);r.onchange=()=>setEQ(i);}
function eqLbl(i){const r=$('eq'+i),v=+r.value;$('eq'+i+'v').textContent=(v>0?'+':'')+v+' dB';fill(r);}
function setEQ(i){return api('/api/eq/set?band='+(i+1)+'&gain='+$('eq'+i).value,'POST').catch(()=>toast('Error al ajustar EQ','e'));}
function resetEQ(){let p=Promise.resolve();for(let i=0;i<5;i++){$('eq'+i).value=0;eqLbl(i);p=p.then(()=>setEQ(i));}p.then(()=>toast('Ecualizador en plano'));}
$('eqOn').onchange=e=>{const on=e.target.checked;$('eq').classList.toggle('dis',!on);
 api('/api/eq/toggle?val='+(on?'on':'off'),'POST').then(()=>toast('Ecualizador '+(on?'activado':'desactivado'))).catch(()=>toast('Error al cambiar EQ','e'));};

/* ---------- Esclavos ---------- */
function loadSlaves(force){return api('/api/slaves').then(r=>r.json()).then(d=>{
 const same=d.length===slaves.length&&d.every((s,i)=>s.mac===slaves[i].mac);
 slaves=d;$('sSl').textContent=d.filter(s=>s.online).length+' / '+d.length;
 if(same&&!force&&d.length){d.forEach(s=>{const id=k(s.mac),t=$('st_'+id),o=$('dt_'+id);
   if(t){t.className='st '+(s.online?'on':'off');t.textContent=s.online?'Online':'Offline';}
   if(o)o.className='dot '+(s.online?'on':'off');});return;}
 render();
}).catch(()=>{if(force)toast('No se pudo obtener la lista de esclavos','e');});}
function render(){const c=$('slaves');
 if(!slaves.length){c.innerHTML='<div class="empty">No hay esclavos registrados todavía.<br>Enciende un esclavo y espera unos segundos.</div>';return;}
 c.innerHTML=slaves.map(s=>{const id=k(s.mac),rv=RV[s.role]||'unassigned',on=s.online?'on':'off';return `<div class="sl">
 <div class="slh"><i class="dot ${on}" id="dt_${id}"></i><div><b>${esc(s.name)}</b><div class="mac">${s.mac}${s.ip?' · '+s.ip:''}</div></div><span class="st ${on}" id="st_${id}">${s.online?'Online':'Offline'}</span></div>
 <div><span class="l">Nombre</span><input type="text" maxlength="15" id="n_${id}" value="${esc(s.name)}"></div>
 <div class="k2"><div><span class="l">Canal</span><select id="r_${id}">${ROLES.map(r=>`<option value="${r[0]}"${r[0]===rv?' selected':''}>${r[1]}</option>`).join('')}</select></div>
 <div><span class="l">Retardo (ms)</span><input type="number" min="0" max="5000" id="d_${id}" value="${s.delay}"></div></div>
 <button class="btn d sm" onclick="rebootOne('${s.mac}')"><svg class="ic" viewBox="0 0 24 24"><path d="M18.4 6.6a9 9 0 1 1-12.8 0M12 2v10"/></svg>Reiniciar este esclavo</button></div>`;}).join('');}
function saveSlaves(){if(!slaves.length){toast('No hay esclavos para guardar','w');return;}
 const u=slaves.map(s=>{const id=k(s.mac);return{mac:s.mac,name:$('n_'+id).value.replace(/[",{}\\]/g,'').trim().slice(0,15)||s.name,role:$('r_'+id).value,delay:String(Math.min(5000,Math.max(0,parseInt($('d_'+id).value)||0)))};});
 const b=$('bSave');b.disabled=true;
 api('/api/slaves/bulk_update','POST',{slaves:u}).then(()=>{toast('Configuración de esclavos guardada');return loadSlaves(true);})
 .catch(()=>toast('Error al guardar esclavos','e')).finally(()=>b.disabled=false);}
function rebootSlaves(){const n=slaves.length;if(!n){toast('No hay esclavos registrados','w');return;}
 ask('¿Reiniciar todos los esclavos?','Se enviará la orden de reinicio a los '+n+' esclavo(s). El master NO se reinicia; el audio de los esclavos se cortará unos segundos.',true,'Reiniciar esclavos').then(ok=>{
  if(!ok)return;api('/api/slaves/reboot','POST').then(()=>{toast('Orden de reinicio enviada a los esclavos','w');setTimeout(()=>loadSlaves(),12000);})
  .catch(()=>toast('No se pudo enviar la orden de reinicio','e'));});}
function rebootOne(mac){const s=slaves.find(x=>x.mac===mac),n=s?s.name:mac;
 ask('¿Reiniciar '+n+'?','Solo se reiniciará este esclavo. El resto del sistema sigue funcionando.',true,'Reiniciar').then(ok=>{
  if(ok)api('/api/slaves/reboot?mac='+encodeURIComponent(mac),'POST').then(()=>toast('Reinicio enviado a '+n,'w')).catch(()=>toast('No se pudo reiniciar '+n,'e'));});}

/* ---------- WiFi ---------- */
document.querySelectorAll('#segWifi button').forEach(b=>b.onclick=()=>{const v=b.dataset.v;
 if(info.wifi_mode&&info.wifi_mode.toLowerCase()===v)return;
 if(v==='sta'&&!info.home_ssid){toast('Primero guarda la red WiFi doméstica','w');return;}
 ask(v==='sta'?'Conectar al WiFi doméstico':'Usar punto de acceso propio','El master se reiniciará y los esclavos cambiarán de red. Puede que tengas que reconectarte a una nueva dirección IP.',false,'Cambiar').then(ok=>{
  if(ok)api('/api/wifi/mode?val='+v,'POST').then(()=>toast('Cambiando modo WiFi… reiniciando','w')).catch(()=>toast('Error al cambiar modo WiFi','e'));});});
function creds(s,p){return{ssid:$(s).value.replace(/["\\]/g,'').trim(),pass:$(p).value.replace(/["\\]/g,'')};}
function saveAP(){const c=creds('apSsid','apPass');
 if(!c.ssid||c.ssid.length>31){toast('El SSID debe tener entre 1 y 31 caracteres','w');return;}
 if(c.pass.length>0&&(c.pass.length<8||c.pass.length>31)){toast('La contraseña del AP debe tener entre 8 y 31 caracteres (o dejar vacía para no cambiarla)','w');return;}
 api('/api/wifi/ap','POST',c).then(()=>{toast('Punto de acceso guardado y enviado a esclavos');info.ap_ssid=c.ssid;$('apPass').value='';}).catch(()=>toast('Error al guardar AP','e'));}
function saveHome(){const c=creds('homeSsid','homePass');
 if(!c.ssid||c.ssid.length>31){toast('El SSID debe tener entre 1 y 31 caracteres','w');return;}
 api('/api/wifi/home','POST',c).then(()=>{toast('WiFi doméstico guardado y enviado a esclavos');info.home_ssid=c.ssid;$('homePass').value='';}).catch(()=>toast('Error al guardar WiFi','e'));}
function bcastWifi(){api('/api/wifi/broadcast','POST').then(()=>toast('Credenciales enviadas a los esclavos')).catch(()=>toast('Error al enviar credenciales','e'));}

loadInfo();loadSlaves();
setInterval(loadInfo,5000);setInterval(()=>loadSlaves(),5000);
</script>
</body></html>
)rawliteral";
