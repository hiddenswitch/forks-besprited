// Run with a release bin directory, Playwright, pngjs and the Aseprite CLI.
// node test/compat/browser_brush.cjs /path/to/web/bin
const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const {execFileSync} = require('node:child_process');
let chromium;
try { ({chromium} = require('playwright')); } catch { ({chromium} = require('playwright-core')); }
const {PNG} = require('pngjs');

const bin = path.resolve(process.argv[2]);
const aseprite = process.env.ASEPRITE || 'aseprite';
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'browser-brush-'));
const fixture = path.join(tmp, 'fixture.aseprite');
const red = [139, 24, 58, 255];
const image = new PNG({width:128, height:128});
for (let i=0; i<image.data.length; i+=4) image.data.set(red, i);
const png = path.join(tmp, 'fixture.png');
fs.writeFileSync(png, PNG.sync.write(image));
execFileSync(aseprite, ['-b', png, '--save-as', fixture]);

const host = `<style>*{margin:0}iframe{width:100vw;height:100vh;border:0}</style>
<iframe src="/besprited.html"></iframe><script>
const iframe = document.querySelector('iframe');
iframe.onload = () => {
  const {port1, port2} = new MessageChannel();
  window.operation = body => new Promise((resolve, reject) => {
    const id = crypto.randomUUID();
    const timer = setTimeout(() => reject(new Error("Timed out awaiting live editor")),15000);
    function receive({data}) {
      if (data.id !== id) return;
      clearTimeout(timer); port1.removeEventListener("message",receive);
      if (data.type === "operation-frame") resolve(Array.from(new Uint8Array(data.bytes)));
      else reject(new Error(data.message));
    }
    port1.addEventListener("message",receive);
    port1.postMessage({...body, type:"editor-operation", id});
  });
  port1.onmessage = async ({data}) => {
    if (data.type === 'ready') {
      const bytes = await (await fetch('/fixture')).arrayBuffer();
      port1.postMessage({type:'open',bytes},[bytes]);
    }
    if (data.type === 'save') {
      window.saved = [...new Uint8Array(data.bytes)];
      port1.postMessage({type:'saved',id:data.id});
    }
  };
  iframe.contentWindow.postMessage({type:'besprited:connect'},location.origin,[port2]);
};</script>`;
const server = http.createServer((req, res) => {
  res.setHeader('Cross-Origin-Opener-Policy','same-origin');
  res.setHeader('Cross-Origin-Embedder-Policy','require-corp');
  if (req.url === '/') {
    res.setHeader('content-type','text/html');
    return res.end(host);
  }
  const file = req.url === '/fixture' ? fixture : path.join(bin, path.basename(req.url));
  if (!fs.existsSync(file)) return res.writeHead(404).end();
  const mime = {'.wasm':'application/wasm','.html':'text/html','.js':'text/javascript'};
  res.setHeader('content-type',mime[path.extname(file)] || 'application/octet-stream');
  fs.createReadStream(file).pipe(res);
});

// Exercise actual browser input. Synthetic PointerEvents bypass raw
// delivery and cannot acquire pointer capture. Check SDL's sample order as
// well as pixels since drawing the same solid line twice looks identical.
async function paintRawCurve(page, canvas, points) {
  await canvas.evaluate(c => {
    window.dragSamples = [];
    window.rawDelivery = { seen: false, regularMoves: 0 };
    window.addEventListener('pointerrawupdate', event => {
      if (event.buttons === 1 && c.hasPointerCapture(event.pointerId)) rawDelivery.seen = true;
    }, { capture: true });
    const send = c.sdlEventHandlerPointerGeneric;
    c.sdlEventHandlerPointerGeneric = event => {
      if (event.buttons === 1) dragSamples.push([event.clientX, event.clientY]);
      send(event);
    };
    c.addEventListener('pointermove', event => {
      if (event.buttons === 1) {
        if (rawDelivery.seen) rawDelivery.regularMoves++;
        dragSamples.push([event.clientX, event.clientY]);
      }
    });
  });
  const cdp = await page.context().newCDPSession(page);
  await page.mouse.move(points[0].x, points[0].y);
  await page.mouse.down();
  const pending = [];
  for (const {x, y} of points.slice(1)) {
    pending.push(cdp.send('Input.dispatchMouseEvent', {
      type: 'mouseMoved', x, y, button: 'left', buttons: 1, pointerType: 'mouse'
    }));
    await page.waitForTimeout(3);
  }
  await Promise.all(pending);
  await page.mouse.up();
  const delivery = await canvas.evaluate(() => window.rawDelivery);
  assert.equal(delivery.regularMoves, 0, 'captured samples must not replay on the canvas');
  console.log('captured raw input:', delivery.seen);
  assert.deepEqual(await canvas.evaluate(() => window.dragSamples),
    points.slice(1).map(({x,y}) => [x,y]), 'one ordered delivery per captured mouse sample');
}

// The two brush footprints on a jump should not dirty the pixels in between.
async function checkHoverJump(page, canvas, origin) {
  const from = {x:origin.x+14,y:origin.y+18};
  const to = {x:origin.x+104,y:origin.y+107};
  await canvas.evaluate(() => {
    window.hoverUploads = [];
    for (const context of [WebGLRenderingContext,WebGL2RenderingContext]) {
      const proto = context.prototype;
      const upload = proto.texSubImage2D;
      proto.texSubImage2D = function(...args) {
        const [, , x,y,w,h] = args;
        hoverUploads.push({x,y,w,h});
        return upload.apply(this,args);
      };
    }
  });
  const move = async point => {
    await page.mouse.move(point.x,point.y);
    await page.waitForFunction(({x,y}) =>
      document.querySelector('iframe').contentWindow.hoverUploads.some(r =>
        r.x<=x && x<r.x+r.w && r.y<=y && y<r.y+r.h),point,{timeout:5000});
  };
  await move(from);
  await canvas.evaluate(()=>window.hoverUploads.length=0);
  await move(to);
  const uploads = await canvas.evaluate(()=>window.hoverUploads);
  const covers = (r,p) => r.x<=p.x && p.x<r.x+r.w && r.y<=p.y && p.y<r.y+r.h;
  assert.ok(uploads.some(r=>covers(r,from)), 'old brush footprint cleared');
  assert.ok(!uploads.some(r=>covers(r,from) && covers(r,to)), 'distant footprints uploaded separately');
}

async function checkFineTouch(canvas, origin) {
  await canvas.evaluate(async (canvas, origin) => {
    const x = origin.x+20, y = origin.y+20;
    const ctx = canvas.getContext('2d');
    const finger = (type, dx, id=1) => new PointerEvent(type, {
      pointerType:'touch',pointerId:id,clientX:x+dx,clientY:y,
      bubbles:true,cancelable:true,buttons:type==='pointerup' ? 0 : 1
    });
    const send = (...args) => canvas.dispatchEvent(finger(...args));
    const wait = ms => new Promise(resolve => setTimeout(resolve,ms));
    const white = dx => ctx.getImageData(x+dx,y,1,1).data.every(v => v===255);
    const expect = async (dx, value) => {
      for (let n=0; n<50 && white(dx)!==value; n++) await wait(10);
      if (white(dx)!==value) throw Error('Unexpected touch pixel at '+dx+', expected white='+value);
    };
    // A quick tap with jitter paints only its origin.
    send('pointerdown',0);
    send('pointermove',1);
    send('pointerup',1);
    await expect(0,true);
    await expect(1,false);
    // A second finger turns the gesture into undo, even after a hold.
    send('pointerdown',8);
    send('pointerdown',18,2);
    await wait(100);
    send('pointermove',9);
    send('pointerup',9);
    send('pointerup',18,2);
    await expect(0,false);
    await expect(8,false);
    // Waiting after an early wobble must not reinterpret it as a drag.
    send('pointerdown',12);
    send('pointermove',13);
    await wait(100);
    send('pointermove',14);
    send('pointerup',14);
    await expect(12,true);
    await expect(14,false);
    // A nearby second tap must release the brush. The next stroke
    // must leave the intervening pixels untouched.
    send('pointerdown',17);
    send('pointerup',17);
    await expect(17,true);
    // A held single finger must show a one-pixel drag before lift.
    // Dispatch both samples together to simulate a busy browser.
    const down = finger('pointerdown',24);
    await wait(100);
    canvas.dispatchEvent(down);
    send('pointermove',25);
    await expect(25,true);
    await expect(24,true);
    send('pointerup',25);
  },origin);
}

async function checkBrush(browser, kind, touchCanvas = false) {
  const page = await browser.newPage({viewport:{width:800,height:650}});
  try {
    if (touchCanvas) await page.addInitScript(() => {
      Object.defineProperty(navigator, 'vendor', {value:'Apple Computer, Inc.'});
      Object.defineProperty(navigator, 'maxTouchPoints', {value:5});
    });
    await page.goto('http://127.0.0.1:' + server.address().port);
    const canvas = page.frameLocator('iframe').locator('canvas');
    let origin;
    for (let i=0; i<40 && !origin; ++i) {
      const screen = PNG.sync.read(await canvas.screenshot({timeout:8000}));
      for (let y=100; y<450 && !origin; ++y) {
        for (let x=180; x<550; ++x) {
          const p = 4*(y*screen.width+x);
          if (red.every((v,c) => screen.data[p+c]===v)) { origin={x,y}; break; }
        }
      }
      if (!origin) await page.waitForTimeout(150);
    }
    assert.ok(origin,'fixture opened');
    if (touchCanvas) await checkFineTouch(canvas,origin);
    const points = Array.from({length:90}, (_,i) => ({
      x:origin.x+14+i, y:origin.y+64+Math.round(Math.sin(i/4)*18)
    }));
    if (kind === 'raw') {
      await checkHoverJump(page, canvas, origin);
      await paintRawCurve(page, canvas, points);
    }
    else await canvas.evaluate(async (canvas, {points,kind}) => {
      const mouse = (type,p,buttons) => canvas.dispatchEvent(new MouseEvent(type,{
        clientX:p.x,clientY:p.y,buttons,button:0,bubbles:true,view:window
      }));
      const pointer = (type,p,buttons,coalesced) => {
        const make = (point) => new PointerEvent(type,{
          clientX:point.x,clientY:point.y,buttons,button:0,bubbles:true,cancelable:true,
          pointerType:kind,pointerId:2,isPrimary:true,pressure:buttons ? .8 : 0
        });
        const event = make(p);
        if (coalesced) Object.defineProperty(event,'getCoalescedEvents',{value:()=>coalesced.map(make)});
        canvas.dispatchEvent(event);
      };
      const delay = ms => new Promise(resolve => setTimeout(resolve,ms));
      if (kind === 'mouse') mouse('mousemove',points[0],0);
      await delay(45);
      pointer('pointerdown',points[0],1);
      if (kind === 'mouse') mouse('mousedown',points[0],1);
      for (let i=0; i<points.length; i+=5) {
        const batch=points.slice(i,i+5);
        pointer('pointermove',batch.at(-1),1,batch);
        if (kind === 'mouse') mouse('mousemove',batch.at(-1),1);
        await delay(10);
      }
      pointer('pointerup',points.at(-1),0);
      if (kind === 'mouse') mouse('mouseup',points.at(-1),0);
    },{points,kind});
    await canvas.focus();
    await page.keyboard.press('Control+s');
    await page.waitForFunction(()=>window.saved?.length>120,null,{timeout:8000});
    const output = path.join(tmp,kind+'.aseprite');
    fs.writeFileSync(output,Buffer.from(await page.evaluate(()=>window.saved)));
    const outputPng = path.join(tmp,kind+'.png');
    execFileSync(aseprite,['-b',output,'--save-as',outputPng]);
    const sprite = PNG.sync.read(fs.readFileSync(outputPng));
    const count = points.filter(p => {
      const idx = 4*((p.y-origin.y)*sprite.width+p.x-origin.x);
      return [0,1,2].every(c => sprite.data[idx+c]===255);
    }).length;
    assert.equal(count,points.length,kind+' saved curve');
    if (touchCanvas) {
      const pixel = x => Array.from(sprite.data.subarray(4*(20*sprite.width+x),4*(20*sprite.width+x+1)));
      for (const x of [0,1,8,9,13,14,15,16,18,19,20,21,22,23]) assert.deepEqual(pixel(x+20),red,"unexpected ink at "+x);
      for (const x of [12,17,24,25]) assert.deepEqual(pixel(x+20),[255,255,255,255]);
      assert.ok(await canvas.evaluate(c => !!c.getContext('2d')));
      const checkCurve = async () => {
        const screen = PNG.sync.read(await canvas.screenshot());
        const isColor = (x,y,color) => color.every((v,c) => screen.data[4*(screen.width*y+x)+c]===v);
        for (let y=100; y<450; ++y) for (let x=180; x<550; ++x) {
          if (!isColor(x,y,red)) continue;
          for (const p of points)
            assert.ok(isColor(x+p.x-origin.x,y+p.y-origin.y,[255,255,255,255]),'touch curve visible');
          return {x,y};
        }
        assert.fail('fixture no longer visible');
      };
      await checkCurve();
      await page.setViewportSize({width:840,height:690});
      await page.waitForFunction(() => document.querySelector('iframe').contentDocument.querySelector('canvas').width===840);
      const before = await checkCurve();
      await page.mouse.move(before.x+25,before.y+25);
      await page.mouse.down({button:'middle'});
      await page.mouse.move(before.x+53,before.y+32,{steps:6});
      await page.mouse.up({button:'middle'});
      await page.mouse.move(30,30);
      assert.deepEqual(await checkCurve(),{x:before.x+28,y:before.y+7});
    }
    console.log(kind+': '+count+'/'+points.length+' saved curve samples');
  } finally { await page.close(); }
}

async function checkEditorOperations(browser) {
  const page = await browser.newPage({viewport:{width:800,height:650}});
  try {
    await page.goto('http://127.0.0.1:'+server.address().port);
    await page.waitForFunction(()=>typeof window.operation==="function");
    const png = bytes => PNG.sync.read(Buffer.from(bytes));
    const capture = async command => png(await page.evaluate(command=>window.operation(command),command));
    const matches = (image,color) => {
      let count=0;
      for (let i=0;i<image.data.length;i+=4) if (color.every((v,c)=>image.data[i+c]===v)) count++;
      return count;
    };
    await page.waitForFunction(()=>document.querySelector('iframe').contentWindow.Module?.projectFileReady);
    let original;
    for (let i=0;i<40;i++) {
      try { original=await capture({action:'capture'}); if (matches(original,red)>0) break; } catch {}
      await page.waitForTimeout(100);
    }
    assert(original && matches(original,red)>0,'captured native editor displays the source sprite');
    const first=[18,212,171,255], second=[252,211,56,255];
    for (const [idx,color] of [first,second].entries()) {
      const pixels = Array.from({length:64},(_,i)=>({x:32+i%8,y:32+Math.floor(i/8),rgba:color}));
      const actual = await capture({action:'paint',frame:0,layer:0,pixels});
      const screenCount=matches(actual,color);
      if(idx===1) assert.equal(matches(actual,first),0,'second pass replaces the first mark');
      const onScreen=PNG.sync.read(await page.frameLocator('iframe').locator('canvas').screenshot());
      const bytes=Buffer.from(await page.evaluate(()=>window.saved));
      const dest=path.join(tmp,'review-'+idx+'.aseprite'), flat=dest+'.png';
      fs.writeFileSync(dest,bytes);
      execFileSync(aseprite,['-b',dest,'--save-as',flat]);
      assert.equal(matches(PNG.sync.read(fs.readFileSync(flat)),color),64,'saved native file contains the exact batch');
      assert(screenCount>=64,'native screenshot contains the edited pixels');
      assert(matches(onScreen,color)>=64,'browser canvas contains the same edit');
      if (process.env.BESPRITED_REVIEW_DIR) {
        fs.mkdirSync(process.env.BESPRITED_REVIEW_DIR,{recursive:true});
        fs.writeFileSync(path.join(process.env.BESPRITED_REVIEW_DIR,'pass-'+(idx+1)+'.png'),PNG.sync.write(actual));
        fs.copyFileSync(dest,path.join(process.env.BESPRITED_REVIEW_DIR,'pass-'+(idx+1)+'.aseprite'));
      }
    }
    console.log("Two native edit, screenshot and saved-document checks passed");
  } finally { await page.close(); }
}

(async () => {
  await new Promise(resolve=>server.listen(0,'127.0.0.1',resolve));
  let browser;
  try {
    browser = await chromium.launch({executablePath:process.env.CHROMIUM,
      args:['--enable-unsafe-swiftshader']});
    await checkEditorOperations(browser);
    for (const kind of ['mouse','raw','pen','touch']) await checkBrush(browser,kind);
    await checkBrush(browser,'touch',true);
  } finally {
    if (browser) await browser.close();
    server.close();
    fs.rmSync(tmp,{recursive:true,force:true});
  }
})().catch(error=>{console.error(error);process.exitCode=1;});
