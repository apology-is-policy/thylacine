#!/usr/bin/env python3
# look.py OUT.png: is page.html really on the picture? Known places have known colours; text, controls and the picture made by the script have left marks.
# look.py OUT.png reach: the same for reach.html. look.py OUT.png find: marks of found text on page.html.
import struct, sys, zlib
b=open(sys.argv[1],'rb').read(); assert b[:8]==b'\x89PNG\r\n\x1a\n','not a PNG'
at=8; data=b''; w=h=0
while at<len(b):
    n,t=struct.unpack('>I4s',b[at:at+8]); c=b[at+8:at+8+n]; at+=12+n
    if t==b'IHDR': w,h,depth,kind,_,_,lace=struct.unpack('>IIBBBBB',c); assert depth==8 and kind in (2,6) and not lace,(depth,kind,lace)
    if t==b'IDAT': data+=c
s=4 if kind==6 else 3; raw=zlib.decompress(data); rows=[]; prev=bytearray(w*s); at=0
for y in range(h):
    f=raw[at]; r=bytearray(raw[at+1:at+1+w*s]); at+=1+w*s
    for i in range(w*s):
        a=r[i-s] if i>=s else 0; u=prev[i]; c=prev[i-s] if i>=s else 0
        if f==1: r[i]=(r[i]+a)&255
        elif f==2: r[i]=(r[i]+u)&255
        elif f==3: r[i]=(r[i]+(a+u)//2)&255
        elif f==4:
            p=a+u-c; pa,pb,pc=abs(p-a),abs(p-u),abs(p-c); r[i]=(r[i]+(a if pa<=pb and pa<=pc else u if pb<=pc else c))&255
    rows.append(r); prev=r
def px(x,y): return tuple(rows[y][x*s:x*s+3])
red=0
def look(name,ok,saw):
    global red; red+=not ok; print(('ok   ' if ok else 'RED  ')+name+('' if ok else f': {saw}'))
def is_(name,x,y,want,by=2):
    p=px(x,y); look(f'{name} at {x},{y}',all(abs(a-b)<=by for a,b in zip(p,want)),f'{p}, wanted {want}')
def done(): print(f'{w} x {h}, {red} red'); sys.exit(1 if red else 0)
if sys.argv[2:]==['reach']:
    W=(255,255,255); green,blue,yellow,brick,teal,violet=(0x0a,0x7f,0x3c),(0x1f,0x6f,0xd0),(0xe0,0xa1,0),(0xc0,0x3a,0x2b),(0,0x8b,0x8b),(0x5a,0x2c,0xa0)
    is_('the ground',10,10,W); is_('the first point',0,0,W)
    for i,(name,c) in enumerate((('translateZ',green),('turned round',blue),('will-change',yellow),('inverted',(0,0,0)),('blurred',brick),('animated',teal),('blended',(0x80,)*3),('masked',violet))): is_(name,70+120*i,50,c)
    is_('beside the blurred box',488,50,W,8); is_('the blurred edge',500,50,(0xdf,0x9c,0x95),24)
    for i,(name,c) in enumerate((('the canvas',blue),('a bitmap from a canvas without a page',brick),(None,W),('fixed',green),('scrolled',teal),('an SVG filter',yellow),('a large canvas',violet),('a canvas drawn by a worker',blue))):
        if name: is_(name,70+120*i,130,c)
    done()
if sys.argv[2:]==['find']: n=sum(px(x,y)==(255,255,0) for y in range(100,h) for x in range(20,w)); look(f'marked text ({n} yellow points)',300<n<60000,n); done()
G=(0xf4,0xf6,0xf1)
is_('the ground',10,10,G); is_('the first point',0,0,G); is_('a box by CSS',70,50,(0x0a,0x7f,0x3c)); is_('its edge outside',19,50,G); is_('its edge inside',20,50,(0x0a,0x7f,0x3c))
is_('the canvas',145,25,(0x1f,0x6f,0xd0)); is_('the ring on it',190,30,(255,255,255),40); is_('the drawing',265,25,(0xe0,0xa1,0x00)); is_('its triangle',310,70,(0x5a,0x2c,0xa0))
is_('the gradient, left',385,50,(242,0,13),8); is_('the gradient, right',474,50,(14,0,241),8); is_('the round box',550,50,(0xc0,0x3a,0x2b)); is_('its cut corner',501,21,G)
is_('half see-through',670,50,tuple(x//2 for x in G),2); is_('the box a script made',790,50,(0,0x8b,0x8b))
def dark(x0,y0,x1,y1): return sum(sum(px(x,y))<300 for y in range(y0,min(y1,h)) for x in range(x0,min(x1,w)))
n=dark(20,100,680,150); look(f'the heading ({n} dark points)',600<n<12000,n)
n=dark(20,150,350,260); look(f'the left column ({n})',300<n<9000,n); n=dark(360,150,680,260); look(f'the right column ({n})',300<n<9000,n)
seen={px(x,y) for y in range(100,h) for x in range(20,min(680,w))}
look('the picture out of the canvas',(0x1f,0x6f,0xd0) in seen,'its blue is nowhere below the boxes')
done()
