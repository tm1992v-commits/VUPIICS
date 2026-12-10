# SPDX-License-Identifier: GPL-3.0-or-later
# Draws the VUPIICS launcher icon (own artwork, TheMelooh). Usage: make_icon.py name bg_top bg_bottom neon ball out_dir
# Disegna un'icona originale: fondo scuro, una "V" fatta da due flipper al neon e una pallina.
import sys, math
from PIL import Image, ImageDraw, ImageFilter
nome, bg1, bg2, neon, palla, out = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6]
def hexc(h): h=h.lstrip('#'); return tuple(int(h[i:i+2],16) for i in (0,2,4))
S=1024
def fondo():
    im=Image.new("RGB",(S,S)); d=ImageDraw.Draw(im); a,b=hexc(bg1),hexc(bg2)
    for y in range(S):
        t=y/S; d.line([(0,y),(S,y)],fill=tuple(int(a[i]+(b[i]-a[i])*t) for i in range(3)))
    return im.convert("RGBA")
def primo_piano(scala=1.0):
    im=Image.new("RGBA",(S,S),(0,0,0,0)); c=S/2
    def p(x,y): return (c+(x-c)*scala, c+(y-c)*scala)
    w=int(70*scala); col=hexc(neon)
    alone=Image.new("RGBA",(S,S),(0,0,0,0)); da=ImageDraw.Draw(alone)
    for (x1,y1,x2,y2) in [(330,360,505,690),(694,360,519,690)]:
        da.line([p(x1,y1),p(x2,y2)],fill=col+(255,),width=w+50)
    alone=alone.filter(ImageFilter.GaussianBlur(40*scala))
    im.alpha_composite(alone)
    d=ImageDraw.Draw(im)
    for (x1,y1,x2,y2) in [(330,360,505,690),(694,360,519,690)]:
        d.line([p(x1,y1),p(x2,y2)],fill=col+(255,),width=w)
        for (x,y) in [(x1,y1),(x2,y2)]:
            q=p(x,y); r=w/2; d.ellipse([q[0]-r,q[1]-r,q[0]+r,q[1]+r],fill=col+(255,))
    q=p(512,270); r=62*scala; pc=hexc(palla)
    for i in range(int(r),0,-1):
        t=i/r; tone=tuple(int(pc[k]*(0.55+0.45*(1-t))+255*0.25*(1-t)) if True else 0 for k in range(3))
        tone=tuple(min(255,v) for v in tone)
        d.ellipse([q[0]-i-r*0.18*(1-t),q[1]-i-r*0.18*(1-t),q[0]+i-r*0.18*(1-t),q[1]+i-r*0.18*(1-t)],fill=tone+(255,))
    return im
import os
os.makedirs(out,exist_ok=True)
sizes={"mdpi":48,"hdpi":72,"xhdpi":96,"xxhdpi":144,"xxxhdpi":192}
fg=primo_piano(0.66)   # zona sicura dell'icona adattiva
for k,s in sizes.items():
    dd=os.path.join(out,"mipmap-"+k); os.makedirs(dd,exist_ok=True)
    fs=int(s*108/48)
    fg.resize((fs,fs),Image.LANCZOS).save(os.path.join(dd,"ic_launcher_foreground.webp"),lossless=True)
    full=fondo(); full.alpha_composite(primo_piano(0.95))
    sq=full.resize((s,s),Image.LANCZOS)
    m=Image.new("L",(s,s),0); ImageDraw.Draw(m).rounded_rectangle([0,0,s-1,s-1],radius=int(s*0.18),fill=255)
    a=sq.copy(); a.putalpha(m); a.save(os.path.join(dd,"ic_launcher.webp"),lossless=True)
    m2=Image.new("L",(s,s),0); ImageDraw.Draw(m2).ellipse([0,0,s-1,s-1],fill=255)
    b=sq.copy(); b.putalpha(m2); b.save(os.path.join(dd,"ic_launcher_round.webp"),lossless=True)
full=fondo(); full.alpha_composite(primo_piano(0.95)); full.save(os.path.join(out,nome+"_icona_1024.png"))
print("ok",out)
