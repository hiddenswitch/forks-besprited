// Run with a release bin directory, Playwright, pngjs and the Aseprite CLI.
// node test/compat/browser_brush.cjs /path/to/web/bin
const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const os = require('node:os');
const path = require('node:path');
const {execFileSync} = require('node:child_process');
const {chromium} = require('playwright');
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

async function checkBrush(browser, kind) {
  const page = await browser.newPage({viewport:{width:800,height:650}});
  try {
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
    const points = Array.from({length:90}, (_,i) => ({
      x:origin.x+14+i, y:origin.y+64+Math.round(Math.sin(i/4)*18)
    }));
    await canvas.evaluate(async (canvas, {points,kind}) => {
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
    console.log(kind+': '+count+'/'+points.length+' saved curve samples');
  } finally { await page.close(); }
}

(async () => {
  await new Promise(resolve=>server.listen(0,'127.0.0.1',resolve));
  let browser;
  try {
    browser = await chromium.launch({executablePath:process.env.CHROMIUM,
      args:['--enable-unsafe-swiftshader']});
    for (const kind of ['mouse','pen','touch']) await checkBrush(browser,kind);
  } finally {
    if (browser) await browser.close();
    server.close();
    fs.rmSync(tmp,{recursive:true,force:true});
  }
})().catch(error=>{console.error(error);process.exitCode=1;});
