#!/usr/bin/env python3
"""Draws the app icon from the installer's block letters (install.sh, logo_frame) and compiles it.

Writes the three layers of AVGen.icon (an Icon Composer document), then Assets.car and AVGen.icns beside it with
actool (Xcode 26 or newer). All of them are tracked: the package installs the two compiled files as they are
(cmake/InstallApp.cmake). Run it again after a change to the drawing or to AVGen.icon/icon.json.
"""
import pathlib
import subprocess

# Units: one text cell is 1 wide and 2 high.
A=[" █████╗ ","██╔══██╗","███████║","██╔══██║","██║  ██║","╚═╝  ╚═╝"]
V=["██╗   ██╗","██║   ██║","██║   ██║","╚██╗ ██╔╝"," ╚████╔╝ ","  ╚═══╝  "]
ROWS=[a+v for a,v in zip(A,V)]           # 17 x 6 cells
STOPS=["#00ffff","#00afff","#5f5fff","#af5fff","#ff5fff","#ff87d7","#ffaf87","#ffff87"]
CW,CH=1.0,2.0
def solid():
    out=[]
    for y,r in enumerate(ROWS):
        x=0
        while x<len(r):
            if r[x]=="█":
                x0=x
                while x<len(r) and r[x]=="█": x+=1
                out.append((x0*CW,y*CH,(x-x0)*CW,CH))
            else: x+=1
    return "".join(f"M{x} {y}h{w}v{h}h{-w}z" for x,y,w,h in out)
def lines(g=0.24):
    # double lines as the terminal draws them: two strokes each side of the cell's middle
    p=[]
    for y,r in enumerate(ROWS):
        for x,c in enumerate(r):
            l,t,rr,b=x,y*2,x+1,y*2+2; cx,cy=x+.5,y*2+1; a,z=cx-g,cx+g; u,d=cy-g,cy+g
            if c=="║": p.append(f"M{a} {t}V{b}M{z} {t}V{b}")
            if c=="═": p.append(f"M{l} {u}H{rr}M{l} {d}H{rr}")
            if c=="╗": p.append(f"M{l} {u}H{z}V{b}M{l} {d}H{a}V{b}")
            if c=="╔": p.append(f"M{rr} {u}H{a}V{b}M{rr} {d}H{z}V{b}")
            if c=="╝": p.append(f"M{l} {d}H{z}V{t}M{l} {u}H{a}V{t}")
            if c=="╚": p.append(f"M{rr} {d}H{a}V{t}M{rr} {u}H{z}V{t}")
    return "".join(p)
def bars(hs,x0,w,y,maxh,gap):
    n=len(hs); bw=(w-gap*(n-1))/n
    return "".join(f"M{x0+i*(bw+gap):.4f} {y}h{bw:.4f}v{-maxh*h:.4f}h{-bw:.4f}z" for i,h in enumerate(hs))
HS=[.30,.52,.86,.62,.40,.66,1,.74,.46,.60,.90,.70,.44,.62,.34,.50,.26]
def grad(id,x1,y1,x2,y2):
    s="".join(f'<stop offset="{i/(len(STOPS)-1):.4f}" stop-color="{c}"/>' for i,c in enumerate(STOPS))
    return f'<linearGradient id="{id}" gradientUnits="userSpaceOnUse" x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}">{s}</linearGradient>'
def layers():
    G=grad("g",0,0,15.5,13)
    k=44; ox=512-17*k/2; oy=512-17.4*k/2
    G+=grad("h",0,0,17,0)
    return G,k,ox,oy,{"lines":f'<path fill="none" stroke="url(#g)" stroke-width=".18" stroke-linejoin="miter" d="{lines()}"/>',
          "letters":f'<path fill="url(#g)" d="{solid()}"/>',
          "bars":f'<path fill="url(#h)" d="{bars(HS,0,17,17.4,4.4,.3)}"/>'}
def svg(inner,defs="",size=1024): return f'<svg xmlns="http://www.w3.org/2000/svg" width="{size}" height="{size}" viewBox="0 0 1024 1024"><defs>{defs}</defs>{inner}</svg>'
def layer_svg(name,op=1):
    G,k,ox,oy,b=layers(); return svg(f'<g opacity="{op}" transform="translate({ox} {oy}) scale({k})">{b[name]}</g>',G)
here = pathlib.Path(__file__).resolve().parent
for n, o in (("lines", .62), ("letters", 1), ("bars", 1)):
    (here / "AVGen.icon/Assets" / f"layer-{n}.svg").write_text(layer_svg(n, o))
subprocess.run(["xcrun", "actool", str(here / "AVGen.icon"), "--compile", str(here), "--app-icon", "AVGen",
                "--output-partial-info-plist", "/dev/null", "--platform", "macosx", "--minimum-deployment-target", "26.0",
                "--target-device", "mac", "--errors", "--warnings"], check=True)
