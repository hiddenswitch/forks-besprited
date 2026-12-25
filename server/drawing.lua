-- The trusted runner supplies input and passes the user source as a string.
-- Only a native edit description crosses the journal boundary, never code.
local source = ...
local function int(n, lo, hi)
  n = assert(math.tointeger(n), "expected integer")
  assert(n >= lo and n <= hi, "value out of range")
  return n
end
local function byte(v) return int(v, 0, 255) end
local function hex(s)
  return (s:gsub(".", function(c) return ("%02x"):format(c:byte()) end))
end
local function label(s)
  assert(type(s) == "string" and utf8.len(s) and #s>0 and #s<=255 and not s:find("%c"),"invalid layer/tag name")
  return hex(s)
end
local function frame(f) return type(f)=="table" and f.frameNumber or f end
local function Point(x,y)
  if type(x)=="table" then return Point(x.x or x[1],x.y or x[2]) end
  return {x=x or 0,y=y or 0}
end
local function Rectangle(x,y,w,h)
  if type(x)=="table" then return Rectangle(x.x,x.y,x.width,x.height) end
  return {x=x or 0,y=y or 0,width=w or 0,height=h or 0}
end
local pc={}
function pc.rgba(r,g,b,a) return byte(r)|(byte(g)<<8)|(byte(b)<<16)|(byte(a or 255)<<24) end
function pc.rgbaR(v) return v&255 end
function pc.rgbaG(v) return v>>8&255 end
function pc.rgbaB(v) return v>>16&255 end
function pc.rgbaA(v) return v>>24&255 end
local function Color(r,g,b,a)
  local idx
  if type(r)=="table" then
    idx=r.index
    r,g,b,a=r.r or r.red or 0,r.g or r.green or 0,r.b or r.blue or 0,r.a or r.alpha or 255
  end
  local v=pc.rgba(r or 0,g or 0,b or 0,a)
  return {red=pc.rgbaR(v),green=pc.rgbaG(v),blue=pc.rgbaB(v),alpha=pc.rgbaA(v),rgbaPixel=v,index=idx}
end
local function unpackColor(v)
  return Color(pc.rgbaR(v),pc.rgbaG(v),pc.rgbaB(v),pc.rgbaA(v))
end
local function pixel(c,indexed)
  if type(c)=="table" then
    if indexed then return byte(assert(c.index,"use a palette index")) end
    return pc.rgba(c.red,c.green,c.blue,c.alpha)
  end
  return int(c,0,indexed and 255 or 0xffffffff)
end
local function Palette(n)
  local p={}
  for i=1,int(n or 256,1,256) do p[i]=0xff000000 end
  function p:setColor(i,c) self[int(i,0,#self-1)+1]=pixel(c,false) end
  function p:getColor(i) local c=unpackColor(self[int(i,0,#self-1)+1]);c.index=i;return c end
  return p
end
local RGB,INDEXED=0,2
local exports,logs={},{}
local function output(...)
  local parts={...}
  for i=1,select("#",...) do parts[i]=tostring(select(i,...)) end
  logs[#logs+1]=table.concat(parts,"\t")
end
local methods={}
local function Image(w,h,mode)
  local spec=type(w)=="table" and w or {width=w,height=h,colorMode=mode or RGB}
  local size=int(spec.width,1,65535)*int(spec.height,1,65535)
  assert(size<=4194304,"image too large")
  local im=setmetatable({width=spec.width,height=spec.height,colorMode=spec.colorMode or RGB,
    mask=spec.transparentColor or 0,spec=spec,pixelsData={}}, {__index=methods})
  if spec.pixelsData then
    im.spec=spec.spec;im.mask=spec.mask
    for k,v in pairs(spec.pixelsData) do im.pixelsData[k]=v end
  end
  return im
end
function methods:getPixel(x,y)
  if x<0 or y<0 or x>=self.width or y>=self.height then return self.mask end
  return self.pixelsData[y*self.width+x+1] or self.mask
end
function methods:drawPixel(x,y,c)
  if x>=0 and y>=0 and x<self.width and y<self.height then
    self.pixelsData[int(y,0,self.height-1)*self.width+int(x,0,self.width-1)+1]=pixel(c,self.colorMode==INDEXED)
  end
end
function methods:clear(c)
  self.pixelsData={}
  local v=pixel(c or self.mask,self.colorMode==INDEXED)
  if v~=self.mask then for i=1,self.width*self.height do self.pixelsData[i]=v end end
end
function methods:clone() return Image(self) end
function methods:pixels(rect)
  rect=rect or Rectangle(0,0,self.width,self.height)
  local x0,y0=math.max(0,rect.x),math.max(0,rect.y)
  local x1,y1=math.min(self.width,rect.x+rect.width),math.min(self.height,rect.y+rect.height)
  local x,y=x0-1,y0
  local mt={__call=function(p,c)
    if c~=nil then self:drawPixel(p.x,p.y,c) else return self:getPixel(p.x,p.y) end
  end}
  return function()
    x=x+1
    if x>=x1 then x,y=x0,y+1 end
    if x<x1 and y<y1 then return setmetatable({x=x,y=y},mt) end
  end
end
function methods:shrinkBounds(bg)
  local l,t,r,b=self.width,self.height,-1,-1
  for p in self:pixels() do
    if p()~=(bg or self.mask) then
      l,t,r,b=math.min(l,p.x),math.min(t,p.y),math.max(r,p.x),math.max(b,p.y)
    end
  end
  if r<0 then return Rectangle() end
  return Rectangle(l,t,r-l+1,b-t+1)
end
local function blend(dst,src,alpha)
  local a=math.floor(pc.rgbaA(src)*alpha/255+0.5)
  if a==0 then return dst end
  local b=pc.rgbaA(dst)*(255-a)/255
  local function channel(get) return math.floor((get(src)*a+get(dst)*b)/(a+b)+0.5) end
  return pc.rgba(channel(pc.rgbaR),channel(pc.rgbaG),channel(pc.rgbaB),math.floor(a+b+0.5))
end
function methods:drawImage(im,pos,opacity,pal)
  pos=pos or Point()
  for p in im:pixels() do
    local x,y,v=p.x+pos.x,p.y+pos.y,p()
    if im.colorMode==INDEXED and v~=im.mask then
      if self.colorMode==INDEXED then self:drawPixel(x,y,v)
      else self:drawPixel(x,y,blend(self:getPixel(x,y),assert(pal[v+1]),opacity or 255)) end
    elseif im.colorMode==RGB then
      assert(self.colorMode==RGB,"cannot quantize RGB to indexed")
      self:drawPixel(x,y,blend(self:getPixel(x,y),v,opacity or 255))
    end
  end
end
function methods:drawSprite(sprite,f,pos)
  pos=pos or Point()
  local function draw(layers,alpha)
    for _,l in ipairs(layers) do
      if l.isVisible then
        local opacity=alpha*l.opacity/255
        if l.isGroup then draw(l.layers,opacity)
        else
          local c=l:cel(f or 1)
          if c then
            assert(l.blendMode=="normal" or l.blendMode=="Normal","drawSprite needs normal blending")
            self:drawImage(c.image,Point(pos.x+c.position.x,pos.y+c.position.y),opacity*c.opacity/255,sprite.palettes[1])
          end
        end
      end
    end
  end
  draw(sprite.layers,255)
end
local active
function methods:saveAs(options)
  assert(#exports<4 and self.width*self.height<=65536,"inline image limit")
  local pal=type(options)=="table" and options.palette or active.palettes[1]
  local bytes={}
  for p in self:pixels() do
    local v=p()
    if self.colorMode==INDEXED then v=v==self.mask and 0 or assert(pal[v+1]) end
    bytes[#bytes+1]=string.pack("<I4",v)
  end
  exports[#exports+1]=self.width.." "..self.height.." "..hex(table.concat(bytes))
  return true
end
local spriteMethods={}
local function base(w,h,mode,mask)
  local spec={width=w,height=h,colorMode=mode,transparentColor=mask}
  return setmetatable({width=w,height=h,colorMode=mode,transparentColor=mask,spec=spec,
    frames={},layers={},all={},cels={},tags={},palettes={},filename=input.name or ""},{__index=spriteMethods})
end
local function addLayer(s,group,parent)
  local l={name=group and "Group" or "Layer",isGroup=group,isImage=not group,
    isVisible=true,isEditable=true,opacity=255,blendMode="normal",parent=parent or s,
    layers={},cels={},sprite=s,index=#s.all}
  function l:cel(f)
    for _,c in ipairs(self.cels) do if c.frameNumber==frame(f) then return c end end
  end
  s.all[#s.all+1]=l
  table.insert(l.parent.layers,l)
  return l
end
function spriteMethods:newLayer(parent) return addLayer(self,false,parent) end
function spriteMethods:newGroup(parent) return addLayer(self,true,parent) end
function spriteMethods:newEmptyFrame()
  local f={frameNumber=#self.frames+1,duration=0.1}
  table.insert(self.frames,f)
  return f
end
function spriteMethods:newFrame(from)
  local sourceFrame=frame(from or #self.frames)
  local f=self:newEmptyFrame()
  f.duration=self.frames[sourceFrame].duration
  for _,l in ipairs(self.all) do
    local c=l:cel(sourceFrame)
    if c then self:newCel(l,f,c.image:clone(),Point(c.position)).opacity=c.opacity end
  end
  return f
end
function spriteMethods:newCel(layer,f,im,pos)
  local n=int(frame(f or 1),1,#self.frames)
  assert(layer.sprite==self and not layer.isGroup,"expected image layer")
  local c=layer:cel(n)
  if not c then
    c={frame=self.frames[n],frameNumber=n,layer=layer,opacity=255}
    table.insert(layer.cels,c);table.insert(self.cels,c)
  end
  c.image=im or Image(self.spec);c.position=pos or Point()
  return c
end
function spriteMethods:newTag(a,b)
  local tag={fromFrame=assert(self.frames[frame(a)]),toFrame=assert(self.frames[frame(b)]),
    name="Tag",aniDir=0,repeats=0,color=Color(0,0,0,255)}
  table.insert(self.tags,tag)
  return tag
end
function spriteMethods:setPalette(p) self.palettes[1]=p end
local function Sprite(w,h,mode)
  local s=base(w,h,mode or RGB,0)
  s:newEmptyFrame();s:newCel(s:newLayer(),1,Image(s.spec))
  s:setPalette(Palette(256))
  return s
end
local save=false
function spriteMethods:saveAs(path)
  if self==active and (not path or path==self.filename) then save=true;return true end
  local im=Image(self.spec);im:drawSprite(self,1)
  return im:saveAs{palette=self.palettes[1]}
end
local m=input.meta
active=base(m.width,m.height,m.indexed and INDEXED or RGB,math.max(0,m.transparentIndex))
local state=input.state
for _,duration in ipairs(state.durations) do active:newEmptyFrame().duration=duration/1000 end
for _,a in ipairs(state.palettes) do
  local pal=Palette(#a-1)
  for i=2,#a do pal[i-1]=a[i] end
  table.insert(active.palettes,pal)
end
local originals={}
for _,l in ipairs(m.layers) do originals[l.index+1]=l end
for _,l in ipairs(originals) do
  local layer=addLayer(active,l.kind=="group")
  layer.name=l.name;layer.isVisible=l.visible;layer.isEditable=l.editable
  layer.opacity=l.opacity;layer.blendMode=l.blendMode
end
active.layers={}
for i,l in ipairs(originals) do
  local layer=active.all[i]
  layer.parent=active.all[l.parentIndex+1] or active
  table.insert(layer.parent.layers,layer)
end
local function encode(im)
  local bits=im.colorMode==INDEXED and "%02x" or "%08x"
  local data={}
  for i=1,im.width*im.height do data[i]=bits:format(pixel(im.pixelsData[i] or im.mask,im.colorMode==INDEXED)) end
  return table.concat(data)
end
local old={}
for _,a in ipairs(state.cels) do
  local im=Image(a[5],a[6],active.colorMode)
  im.mask=active.transparentColor
  local size=m.indexed and 2 or 8
  for i=1,#a[8],size do im.pixelsData[(i-1)//size+1]=tonumber(a[8]:sub(i,i+size-1),16) end
  local c=active:newCel(active.all[a[1]+1],a[2]+1,im,Point(a[3],a[4]))
  c.opacity=a[7];old[c]=a
end
for _,a in ipairs(state.tags) do
  local tag=active:newTag(a[1]+1,a[2]+1)
  tag.repeats=a[3];tag.aniDir=a[4];tag.color=unpackColor(a[5]);tag.name=a[6]
end
local app={activeSprite=active,sprite=active,params=input.params,pixelColor=pc,
  activeFrame=active.frames[input.frame+1],activeLayer=active.all[(input.layer or 0)+1]}
app.activeCel=app.activeLayer and app.activeLayer:cel(app.activeFrame)
if app.activeLayer and not app.activeLayer.isGroup and not app.activeCel then
  app.activeCel=active:newCel(app.activeLayer,app.activeFrame,Image(active.spec))
  old[app.activeCel]={virtual=true}
end
app.activeImage=app.activeCel and app.activeCel.image
function app.transaction(name,fn) return (fn or name)() end
function app.refresh() end
local env={app=app,Point=Point,Rectangle=Rectangle,Color=Color,Palette=Palette,
  Image=Image,Sprite=Sprite,ColorMode={RGB=RGB,INDEXED=INDEXED},
  AniDir={FORWARD=0,REVERSE=1,PING_PONG=2},
  print=output,assert=assert,error=error,ipairs=ipairs,pairs=pairs,next=next,select=select,
  tonumber=tonumber,tostring=tostring,type=type,pcall=pcall,_VERSION=_VERSION}
-- Copy library tables so user code cannot alter the serializer.
for key,lib in pairs{math=math,string=string,table=table,utf8=utf8} do
  env[key]={}
  for k,v in pairs(lib) do if k~="dump" then env[key][k]=v end end
end
string.dump=nil
local chunk,err=load(source,"@workshop","t",env)
if not chunk then error(err,0) end
chunk()
local plan={}
local function emit(...) plan[#plan+1]=table.concat({...}," ") end
assert(active.width==m.width and active.height==m.height,"cannot resize the active sprite")
for i,f in ipairs(active.frames) do
  if i>#state.durations then emit("F") end
  local ms=int(math.floor(f.duration*1000+0.5),1,65535)
  if ms~=state.durations[i] then emit("D",i-1,ms) end
end
for i,pal in ipairs(active.palettes) do
  local a=state.palettes[i]
  local changed=#pal~=#a-1
  local colors={}
  for j,v in ipairs(pal) do colors[j]=pixel(v,false);changed=changed or v~=a[j+1] end
  if changed then emit("P",a[1],#pal,table.concat(colors," ")) end
end
if m.indexed and active.transparentColor~=m.transparentIndex then emit("M",byte(active.transparentColor)) end
for i,l in ipairs(active.all) do
  if not originals[i] then emit(l.isGroup and "G" or "L",-1,label(l.name)) end
end
for i,l in ipairs(active.all) do
  local origin=originals[i]
  local parent=l.parent==active and -1 or int(l.parent.index,0,#active.all-1)
  if not origin or l.name~=origin.name or parent~=origin.parentIndex or l.isVisible~=origin.visible or l.opacity~=origin.opacity then
    emit("R",i-1,parent,l.isVisible and 1 or 0,byte(l.opacity),label(l.name))
  end
end
for i,t in ipairs(active.tags) do
  local a=state.tags[i]
  local start,stop=int(frame(t.fromFrame),1,#active.frames)-1,int(frame(t.toFrame),1,#active.frames)-1
  local repeats,dir,tint=int(t.repeats,0,65535),int(t.aniDir,0,2),pixel(t.color,false)
  if not a or start~=a[1] or stop~=a[2] or repeats~=a[3] or dir~=a[4] or tint~=a[5] or t.name~=a[6] then
    emit("T",a and i-1 or -1,start,stop,repeats,dir,tint,label(t.name))
  end
end
for _,c in ipairs(active.cels) do
  local im,a=c.image,old[c]
  local x,y=int(c.position.x,-32768,32767),int(c.position.y,-32768,32767)
  assert(im.colorMode==active.colorMode,"cel color mode mismatch")
  if not (a and a.virtual and next(im.pixelsData)==nil) and
      (not a or x~=a[3] or y~=a[4] or im.width~=a[5] or im.height~=a[6] or c.opacity~=a[7] or encode(im)~=a[8]) then
    emit("C",int(c.layer.index,0,#active.all-1),int(c.frameNumber,1,#active.frames)-1,x,y,
      int(im.width,1,65535),int(im.height,1,65535),byte(c.opacity))
    local last,n=nil,0
    for i=1,im.width*im.height do
      local v=pixel(im.pixelsData[i] or im.mask,m.indexed)
      if last and v~=last then emit(n,last);n=0 end
      last,n=v,n+1
    end
    emit(n,last)
  end
end
return table.concat({hex(table.concat(logs,"\n"):sub(1,16384)),save and "1" or "0",table.concat(plan," "),table.concat(exports,"\n")},"\n")
