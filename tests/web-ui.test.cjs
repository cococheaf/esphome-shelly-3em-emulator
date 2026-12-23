const assert = require('node:assert/strict');
const { chromium, webkit } = require('playwright');
const { example, html, messages } = require('./preview.cjs');

const devices = [
  { width: 1440, height: 900 }, { width: 1080, height: 810 }, { width: 810, height: 1080 },
  { width: 768, height: 1024 }, { width: 390, height: 844 }, { width: 320, height: 568 }
];

async function layout(page, label) {
  const overflow = await page.evaluate(() => [...document.querySelectorAll('body,main,header,.phase,button,dt,dd,summary,.notice,span,h1,h2,input')].filter(el =>
    el.clientWidth && el.scrollWidth > el.clientWidth + 2).map(el=>el.id || el.textContent.slice(0,40)));
  assert.deepEqual(overflow, [], label+' overflow: '+overflow.join(', '));
}

async function setup(browser, viewport) {
  const page = await browser.newPage({ viewport, deviceScaleFactor: 2 });
  page.setDefaultTimeout(5000);
  const state = { ...example(), errors: [], logCount: 0, posts: [], step: 0 };
  page.on('pageerror', e => state.errors.push(e.message));
  page.on('dialog', async d => { state.errors.push('Native dialog');await d.dismiss(); });
  await page.route('**/*', async route=>{
    const req=route.request(), url=new URL(req.url());
    const reply=obj=>route.fulfill({ json:obj });
    if(url.origin!=='http://device.test') {
      state.errors.push('External resource '+url.origin);
      return route.abort();
    }
    const p=url.pathname;
    if(p==='/')return route.fulfill({contentType:'text/html',body:html});
    if(req.method()==='POST'){
      const headers=req.headers();
      const action=headers['x-emulator-action'];
      state.posts.push({path:p,action,body:req.postData()});
      if(headers['x-emulator-key']!=='test-action-key-00000')return route.fulfill({status:403,body:'denied'});
      const m=state.status;
      if(action==='reboot'){m.boot_id++;state.history.boot_id=m.boot_id;m.uptime_s=1}
      else {
        const active=action!=='stop';
        m.pairing_active=m.diagnostic.ap_running=active;
        m.pairing_remaining_s=active?593:0;
        m.pairing_ssid=active?'ShellyPro3EM-DEMO':'';
        if(action==='factory-reset')m.mqtt_connected=m.mqtt_enabled=false;
      }
      return reply({accepted:true});
    }
    if(p==='/emu/status'){
      if(state.error)return route.fulfill({status:503,body:'offline'});
      if(state.hang)return;
      return reply(state.status);
    }
    if(p==='/emu/history')return reply(state.history);
    if(p==='/emu/mqtt'){
      state.logCount++;
      const log=messages(state.status,state.step);
      if(state.failed){log.messages[0].queued=false;log.messages[0].method='<b>Not HTML</b>'}
      if(state.empty)log.messages=[];
      return reply(log);
    }
    state.errors.push('Unexpected request '+p);return route.abort();
  });
  await page.goto('http://device.test/');
  await page.waitForFunction(()=>document.querySelector('#sync-text').textContent==='Live'&&document.querySelector('#empty').hidden);
  return {page,state};
}

async function refresh(page) {
  const ready=page.waitForResponse(r=>r.url().endsWith('/emu/status'));
  await page.evaluate(()=>document.dispatchEvent(new Event('visibilitychange')));
  await ready;
  await page.waitForFunction(()=>!loading);
}

async function overview(browser, viewport) {
  const {page,state}=await setup(browser,viewport);
  const label=viewport.width+' px';
  try {
    assert.equal(await page.locator('#flow-label').textContent(),'Einspeisung');
    assert.equal(await page.locator('#frequency').textContent(),'50,01 Hz');
    assert.equal(await page.locator('#send-status').textContent(),'Eingereiht vor 1 s');
    assert.equal(await page.locator('.phase').count(),3);
    const canvas=await page.locator('canvas').evaluate(canvas=>{
      const c=canvas.getContext('2d'), pixels=c.getImageData(0,0,canvas.width,canvas.height).data;
      let green=0,orange=0;
      for(let i=0;i<pixels.length;i+=4) if(pixels[i+3]>160) {
        if(pixels[i+1]-pixels[i]>75)green++;
        if(pixels[i]-pixels[i+2]>100)orange++;
      }
      return {green,orange};
    });
    assert.ok(canvas.green>50&&canvas.orange>50, label+' signed chart');
    await layout(page,label+' overview');
    if([1080,810].includes(viewport.width))
      assert.ok(await page.evaluate(()=>document.documentElement.scrollHeight<=innerHeight),label+' vertical overflow');
    await page.click('[data-minutes="5"]');
    assert.equal(await page.locator('[aria-pressed=true][data-minutes]').getAttribute('data-minutes'),'5');
    await page.locator('canvas').hover();assert.equal(await page.locator('#tip').isVisible(),true);
    await page.click('#energy');
    await page.click('#theme');
    assert.equal(await page.locator('html').getAttribute('class'),'light');
    await layout(page,label+' counters');
    assert.equal(state.logCount,0,'No MQTT history request on overview');
    await page.click('[data-page="diagnostics"]');
    await page.locator('#traffic summary').first().waitFor();
    assert.equal(await page.locator('#traffic summary').count(),10);
    await page.locator('#traffic summary').first().click();
    await page.waitForFunction(()=>document.getElementById('pause').getAttribute('aria-pressed')==='true');
    assert.match(await page.locator('#traffic pre').first().textContent(),/total_act_power/);
    const before=state.logCount;
    state.step=10;state.failed=true;await refresh(page);
    assert.equal(before,state.logCount,'Open details pause updates');
    await layout(page,label+' diagnosis');
    await page.click('#pause');
    await page.getByText('Sendefehler',{exact:true}).first().waitFor();
    assert.equal(await page.locator('#traffic summary b').count(),0);
    await page.click('#copy');
    const report=await page.locator('#report').inputValue();
    assert.ok(report.includes('Firmware'));
    assert.doesNotMatch(report,/broker\.example|shellypro3em-demo|192\.0\.2\.|test-action/);
    await page.click('[data-page="device"]');
    await page.click('#reset-button');
    assert.equal(await page.locator('#key').getAttribute('type'),'password');
    await layout(page,label+' device');
    await page.click('#cancel');assert.equal(state.posts.length,0);
    assert.deepEqual(state.errors,[]);
  } finally {await page.close()}
}

async function embedding(browser) {
  const home = 'http://192.0.2.18:8123';
  const device = 'http://192.0.2.19';
  const policy = { 'Content-Security-Policy': "frame-ancestors 'self' " + home };
  for (const [parent, headers, allowed] of [
    [home, policy, true],
    ['http://192.0.2.18:8124', policy, false],
    ['http://192.0.2.20:8123', policy, false],
    [home, { 'X-Frame-Options': 'SAMEORIGIN' }, false],
  ]) {
    const page = await browser.newPage({ viewport: { width: 1080, height: 810 } });
    const meter = example();
    let documentRequested = false, meterRequested = false;
    try {
      await page.route('**/*', route => {
        const url = new URL(route.request().url());
        if (url.origin === parent) return route.fulfill({
          contentType: 'text/html',
          body: `<iframe sandbox="allow-scripts allow-same-origin allow-forms" src="${device}/"></iframe>`,
        });
        if (url.origin !== device) return route.abort();
        if (url.pathname === '/') {
          documentRequested = true;
          return route.fulfill({ contentType: 'text/html', headers, body: html });
        }
        if (url.pathname === '/emu/status') {
          meterRequested = true;
          return route.fulfill({ json: meter.status });
        }
        if (url.pathname === '/emu/history') return route.fulfill({ json: meter.history });
        return route.abort();
      });
      await page.goto(parent + '/dashboard');
      assert.equal(documentRequested, true);
      const frame = page.frameLocator('iframe');
      if (allowed) await frame.getByText('Live', { exact: true }).waitFor({ timeout: 5000 });
      assert.equal(await frame.locator('#sync-text').count(), allowed ? 1 : 0);
      assert.equal(meterRequested, allowed, parent);
    } finally { await page.close(); }
  }
}

async function scenarios(browser) {
  const {page,state}=await setup(browser,{width:390,height:844});
  const m=state.status;
  const content=id=>page.locator('#'+id).textContent();
  const confirm=async (button,verb,path)=>{
    await page.click('#'+button+'-button');
    if(verb==='factory-reset'){
      const count=state.posts.length;
      await page.fill('#key','test-action-key-00000');
      await page.click('#submit');assert.equal(count,state.posts.length);
      await page.fill('#confirm','RESET');
    }
    await page.fill('#key','test-action-key-00000');
    await page.click('#submit');
    await page.locator('#access').waitFor({state:'hidden'});
    await refresh(page);
    assert.deepEqual(state.posts.at(-1),{action:verb,path:'/emu/'+path,body:verb==='factory-reset'?'{"confirm":"RESET"}':null});
    assert.equal(await content('action-note'),'Vom Gerät bestätigt.');
    assert.equal(await page.inputValue('#key'),'');
    assert.doesNotMatch(await page.evaluate(()=>JSON.stringify([localStorage,sessionStorage])),/test-action/);
  };
  try {
    m.power=0;await refresh(page);
    assert.equal(await content('total-power'),'0');
    assert.equal(await content('flow-label'),'Ausgeglichen');
    m.power=620;await refresh(page);
    assert.equal(await content('flow-label'),'Netzbezug');
    m.power_age_s=350;m.measurement_stale=true;await refresh(page);
    assert.equal(await content('flow-label'),'Letzter Messwert');
    assert.equal(await page.locator('#flow').getAttribute('data-side'),'');
    m.measurements_ready=false;m.diagnostic.pause_on_stale=true;await refresh(page);
    assert.match(await content('message'),/pausiert/);
    m.measurement_stale=false;m.power=null;m.frequency_configured=false;m.phases[0].import_wh=null;
    m.ha_connected=false;m.phases[1].current=null;await refresh(page);
    assert.equal(await content('total-power'),'--');
    assert.equal(await page.locator('.import').first().textContent(),'--');
    assert.equal(await page.locator('.c').nth(1).textContent(),'--');
    assert.equal(await page.locator('#frequency').isVisible(),false);
    assert.equal(await content('ha-status'),'Getrennt');
    Object.assign(m,example().status);
    m.diagnostic.clock_valid=false;await refresh(page);
    assert.match(await content('send-status'),/Uhrzeit/);
    m.diagnostic.clock_valid=true;m.mqtt_enabled=m.mqtt_connected=false;await refresh(page);
    assert.equal(await content('mqtt-status'),'Nicht eingerichtet');
    m.mqtt_enabled=m.mqtt_connected=true;
    state.error=true;await refresh(page);
    assert.equal(await content('sync-text'),'Offline');
    assert.equal(await content('mqtt-status'),'Unbekannt');
    assert.equal(await page.locator('#pairing-button').isDisabled(),true);
    state.error=false;await refresh(page);
    assert.equal(await content('sync-text'),'Live');
    await page.click('[data-page=device]');
    await page.click('#pairing-button');
    await page.fill('#key','a-wrong-example-key-000');
    await page.click('#submit');
    await page.getByText('Aktionsschlüssel abgelehnt.').waitFor();
    assert.equal(await page.inputValue('#key'),'');
    await page.click('#cancel');
    await confirm('pairing','pair','pairing');
    assert.match(await content('pair-state'),/9:53/);
    await confirm('pairing','stop','pairing');
    await confirm('reboot','reboot','reboot');
    assert.ok(m.mqtt_enabled);
    await confirm('reset','factory-reset','factory-reset');
    assert.ok(!m.mqtt_enabled&&m.pairing_active);
    state.empty=true;
    await page.click('[data-page="diagnostics"]');
    await page.getByText('MQTT ist nicht eingerichtet.').waitFor();
    assert.equal(await page.locator('#traffic summary').count(),0);
    assert.deepEqual(state.errors,[]);
  } finally {await page.close()}
}

(async()=>{
  for (const engine of [chromium,webkit]){
    const browser=await engine.launch({headless:true});
    try{
      await embedding(browser);
      console.log(engine.name(),'iframe allowlist and default protection OK');
      for (const viewport of devices) {
        await overview(browser,viewport);
        console.log(engine.name(),viewport.width,'OK');
      }
      await scenarios(browser);
      console.log(engine.name(),'states and actions OK');
    } finally {await browser.close()}
  }
})().catch(err=>{console.error(err);process.exitCode=1});
