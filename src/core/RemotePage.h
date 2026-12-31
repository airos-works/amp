// Served directly from the executable, without external scripts or fonts.
#pragma once
namespace amp {
constexpr char kRemotePage[] = R"HTML(<!doctype html>
<html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Amp Remote</title>
<style>
*{box-sizing:border-box}
body{margin:auto;padding:24px 18px;max-width:850px;background:#111820;color:#f7fbff;font:16px system-ui,sans-serif;color-scheme:dark}
header,.row,nav{display:flex;align-items:center;gap:10px}
header,nav{justify-content:space-between}
h1{font-size:20px}h2{margin:0 0 4px;overflow-wrap:anywhere}
section,form{border-radius:20px;padding:20px;background:#20303e;margin:14px 0 26px}
input,button{color:inherit;font:inherit;min-height:44px;border:0;border-radius:12px;padding:8px 14px;background:#304555;max-width:100%}
button{cursor:pointer;font-weight:600}button:hover{background:#426075}button:disabled{opacity:.45;cursor:default}
.primary{background:#83e7cf;color:#092632}.primary:hover{background:#a1ffe7}
input{min-width:0;flex:1;accent-color:#83e7cf}input[type=range]{padding:0}
#controls{justify-content:center;flex-wrap:wrap;margin:4px 0 12px}
small,#by,#count{color:#bfceda;display:block;font-weight:400}
#by{overflow-wrap:anywhere}#status{color:#83e7cf}#seek{width:100%}
#list .row{border-bottom:1px solid #283644;padding:6px 0}
.song{flex:1;text-align:left;background:transparent;overflow-wrap:anywhere}
#search{width:100%;margin:10px 0}#volume{max-width:200px}
nav{margin:14px 0}#code{text-transform:uppercase}
</style>
<header><h1>Amp Remote</h1><span id="status" role="status"></span></header>
<form id="pair"><p>Enter the access code shown under Remote on the player.</p>
<div class="row"><input id="code" aria-label="Access code" autocomplete="off" spellcheck="false" required>
<button class="primary">Connect</button></div></form>
<main hidden id="main">
<section>
<h2 id="title"></h2><div id="by"></div>
<div class="row"><span id="elapsed"></span><input type="range" id="seek" aria-label="Seek" min="0" step="1000"><span id="length"></span></div>
<div class="row" id="controls"><button data-action="previous">Previous</button>
<button class="primary" id="play">Play</button><button data-action="next">Next</button></div>
<div class="row"><label for="volume">Volume</label><input type="range" id="volume"><button data-action="stop">Stop</button></div>
</section>
<header><h2>Library</h2><span id="count"></span></header>
<input type="search" id="search" maxlength="64" aria-label="Search library" placeholder="Search songs, artists or albums">
<div id="list"></div>
<nav><button id="back">Back</button><button id="disconnect">Disconnect</button><button id="more">More</button></nav>
</main>
<script>
const el = id => document.getElementById(id);
let code='', offset=0, version=0, total=-1, current=0, timer, searchTimer;
function disconnect(){
  clearTimeout(timer); version++; code=''; total=-1; offset=0; el('search').value='';
  el('main').hidden=true; el('pair').hidden=false; el('list').replaceChildren();
}
async function api(path,method='GET'){
  const key=code;
  const r=await fetch('/v1/'+path,{method,headers:{Authorization:'Bearer '+key}});
  if(key!==code) throw Error('Disconnected');
  if(r.status===401){disconnect(); throw Error('Check the access code')}
  if(!r.ok) throw Error('Request failed ('+r.status+')');
  if(method==='GET') return r.json();
}
function report(e){el('status').textContent=e.message}
async function action(path){
  try{await api(path,'POST'); setTimeout(refresh,160);return true}
  catch(e){report(e);return false}
}
function time(ms){
  const s=Math.floor(ms/1000);
  return Math.floor(s/60)+':'+String(s%60).padStart(2,'0');
}
function detail(t){return [t.artist,t.album].filter(Boolean).join(' · ')}
function highlight(){
  for(const b of el('list').querySelectorAll('.song'))
    b.style.color=Number(b.dataset.id)===current?'#83e7cf':'';
}
async function browse(start){
  const request=++version;
  try{
    const data=await api('tracks?offset='+start+'&q='+encodeURIComponent(el('search').value));
    if(request!==version)return;
    offset=start;
    const end=start+data.tracks.length;
    el('count').textContent=end>start?(start+1)+'–'+end+' of '+data.total:'No songs';
    el('back').disabled=!offset; el('more').disabled=end>=data.total;
    el('list').replaceChildren();
    for(const t of data.tracks){
      const row=document.createElement('div'), song=document.createElement('button'),
        by=document.createElement('small'), queue=document.createElement('button');
      row.className='row'; song.className='song'; song.dataset.id=t.id;
      song.textContent=t.title||'Untitled'; by.textContent=detail(t);
      song.append(by); song.onclick=()=>action('play/'+t.id);
      queue.textContent='Play next';
      queue.onclick=async()=>{
        queue.disabled=true;
        if(await action('queue/'+t.id))queue.textContent='Queued';
        setTimeout(()=>{queue.textContent='Play next';queue.disabled=false},1600);
      };
      row.append(song,queue); el('list').append(row);
    }
    highlight();
  }catch(e){report(e)}
}
async function refresh(){
  clearTimeout(timer);
  if(!code)return;
  try{
    const s=await api('state');
    el('pair').hidden=true; el('main').hidden=false; el('status').textContent=s.state;
    el('title').textContent=s.track?s.track.title:'Ready to play';
    el('by').textContent=s.track?detail(s.track):'Choose a song from the library';
    el('elapsed').textContent=time(s.positionMs); el('length').textContent=time(s.durationMs);
    el('seek').disabled=!s.durationMs; el('seek').max=s.durationMs;
    if(!el('seek').matches(':active'))el('seek').value=s.positionMs;
    if(!el('volume').matches(':active'))el('volume').value=Math.round(s.volume*100);
    el('play').textContent=s.state==='playing'?'Pause':'Play';
    el('play').onclick=()=>action(s.state==='playing'?'pause':'play');
    if(current!==(s.track?.id||0)){current=s.track?.id||0;highlight()}
    if(total!==s.count){total=s.count;browse(offset>=total?0:offset)}
  }catch(e){report(e)}
  clearTimeout(timer);
  if(code)timer=setTimeout(refresh,1300);
}
el('pair').onsubmit=e=>{
  e.preventDefault();
  code=el('code').value.toUpperCase().replace(/\s/g,'');
  if(!code){el('status').textContent='Enter an access code';return}
  el('code').value=''; refresh()
};
el('disconnect').onclick=()=>{disconnect();el('status').textContent=''};
el('seek').onchange=e=>action('seek/'+e.target.value);
el('volume').onchange=e=>action('volume/'+e.target.value);
for(const b of document.querySelectorAll('[data-action]'))b.onclick=()=>action(b.dataset.action);
el('search').oninput=()=>{clearTimeout(searchTimer);searchTimer=setTimeout(()=>browse(0),250)};
function page(n){browse(n);el('search').scrollIntoView()}
el('more').onclick=()=>page(offset+100);
el('back').onclick=()=>page(Math.max(0,offset-100));
</script></html>)HTML";
} // namespace amp
