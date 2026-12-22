// Standalone design preview and deterministic data for the browser tests. No device requests.
const fs = require('node:fs');
const path = require('node:path');
const html = fs.readFileSync(path.join(__dirname, '../components/shelly_pro_3em_emu/web_ui.html'), 'utf8');

function example() {
  const phase = (power,voltage,current,pf,import_wh,export_wh)=>({
    power, voltage, current, pf, import_wh, export_wh,
    power_age_s:2, voltage_age_s:2, current_age_s:4, pf_age_s:2, import_age_s:25, export_age_s:18
  });
  const status = {
    model:'Shelly Pro 3EM Gen2', id:'shellypro3em-demo', firmware:'1.2.0-beta.1-emu',boot_id:42,
    ha_connected:true,measurements_ready:true,measurement_stale:false,stale_after_s:300,
    power:-1840,power_age_s:2,frequency_configured:true,frequency:50.01,frequency_age_s:4,
    import_wh:9248312,export_wh:12607512,import_age_s:25,export_age_s:18,
    phases:[phase(-1120,231.3,4.91,0.99,3502540,4778572),phase(365,230.9,1.81,0.87,2745580,3105310),
            phase(-1085,232.4,4.75,0.98,3000192,4723630)],
    mqtt_enabled:true,mqtt_connected:true,mqtt_server:'broker.example',
    wifi_connected:true,wifi_ip:'192.0.2.42',wifi_rssi:-54,pairing_active:false,pairing_ssid:'',
    pairing_remaining_s:0,uptime_s:184200,reset_reason:'power_on',
    diagnostic:{ap_running:false,ap_clients:0,clock_valid:true,rpc_ntf:true,status_ntf:false,
      pause_on_stale:false,publish_interval_ms:1000,broker_connections:1,status_publish_successes:0,
      status_publish_failures:0,notification_publish_successes:187252,notification_publish_failures:0,
      mqtt_rpc_received:3,mqtt_control_received:2,power_queue_age_s:1,power_queue_failed:false,
      status_queue_age_s:null,announce_publish_successes:1,free_heap:137522,min_free_heap:109353},
  };
  const points=[[0,-670],[21,-960],[43,-820],[56,-510],[64,-1050],[85,-1190],[87,710],[102,920],[119,450],
    [128,760],[133,1620],[150,1420],[158,1120],[160,-850],[180,-1080],[215,-1560],[227,-810],[240,-1080],
    [255,-950],[271,-1250],[274,320],[287,615],[301,380],[303,-1030],[328,-1250],[345,-1360],[360,-1840]];
  const values=Array.from({length:361},(_,i)=>{
    const j=points.findIndex(pair=>pair[0]>=i);
    if(!j||i===360)return points[j][1];
    const [x0,y0]=points[j-1], [x1,y1]=points[j];
    return Math.round(y0+(y1-y0)*(i-x0)/(x1-x0)+70*Math.sin(i/2.5)+38*Math.cos(2.4*i)+36*Math.sin(1.7*i));
  });
  const history={boot_id:status.boot_id,end_s:status.uptime_s,uptime_s:status.uptime_s,step_s:5,values};
  return {status,history};
}

function messages(status,elapsed=0) {
  const messages=Array.from({length:10},(_,i)=>{
    const seq=501+elapsed-i;
    const item={seq,uptime_s:status.uptime_s+elapsed-i,dir:'tx',topic:'~/events/rpc',queued:true,bytes:421,method:'NotifyStatus',component:'em:0'};
    if(seq%10===8)return {...item,method:'status_update',topic:'~/command',dir:'rx',bytes:13,component:undefined};
    if(seq%10===9)return {...item,component:'emdata:0',data:{total_act:status.import_wh,total_act_ret:status.export_wh}};
    const p=Math.round(-1840+65*Math.sin(seq));
    return {...item,data:{a_voltage:231.3,a_current:4.91,a_act_power:p+720,a_freq:50.01,b_act_power:365,c_act_power:-1085,total_act_power:p}};
  });
  return {boot_id:status.boot_id,uptime_s:status.uptime_s+elapsed,messages};
}

function demo() {
  const {status,history}=example();
  const start=Date.now();
  window.fetch=async (url,options={})=>{
    if(options.method==='POST')return {ok:false,status:403};
    const elapsed=Math.floor((Date.now()-start)/1000);
    if(url==='/emu/mqtt')return {ok:true,json:async()=>messages(status,elapsed)};
    if(url==='/emu/status')return {ok:true,json:async()=>({...status,uptime_s:status.uptime_s+elapsed})};
    if(url==='/emu/history')return {ok:true,json:async()=>({...history,uptime_s:history.uptime_s+elapsed,end_s:history.end_s+elapsed})};
    throw Error('Preview: no network');
  };
  document.querySelector('.brand small').textContent='Emulator · Vorschau';
  document.querySelector('#device h2').textContent='Gerät · nur Vorschau';
  document.querySelectorAll('#device button').forEach(button=>button.hidden=true);
}

if(require.main===module) {
  const out=process.argv[2]||'preview.html';
  const preview=html.replace('<script>', '<script>\n'+example+'\n'+messages+'\n('+demo+')();\n</script>\n<script>');
  fs.writeFileSync(out,preview);
  console.log(out);
}
module.exports={example,html,messages};
