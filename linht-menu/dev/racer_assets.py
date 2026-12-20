#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The pictures of FART Racer: small 3D models (signed distance fields), ray
marched, 96 sides of each kart, and the title. 8 bit with a palette for each
group, 0 is transparent.

usage: racer_assets.py    in this folder: ../racer_assets.bin and ../racer_assets.h
       racer_assets.py DIR    into DIR, with sheet.png to look at
Needs numpy and Pillow.
"""
import numpy as np, os, sys
from multiprocessing import Pool
from PIL import Image
A=np.float32
def L(*v): return np.sqrt(sum(x*x for x in v))
def box(p,c,h,r=0.,rot=0.):
    x,y,z=p[0]-c[0],p[1]-c[1],p[2]-c[2]
    if rot: cs,sn=np.cos(rot),np.sin(rot); x,y=cs*x+sn*y,-sn*x+cs*y
    q=[abs(x)-h[0]+r,abs(y)-h[1]+r,abs(z)-h[2]+r]
    return L(*[np.maximum(a,0) for a in q])+np.minimum(np.maximum(q[0],np.maximum(q[1],q[2])),0)-r
def ball(p,c,r): return L(p[0]-c[0],p[1]-c[1],p[2]-c[2])-r
def cap(p,a,b,r,r2=None):
    a=np.array(a,A);b=np.array(b,A);d=b-a
    t=np.clip(sum((p[i]-a[i])*d[i] for i in range(3))/(d@d),0,1)
    return L(*[p[i]-a[i]-d[i]*t for i in range(3)])-(r if r2 is None else r+(r2-r)*t)
def cyl(p,c,r,h):
    a=L(p[0]-c[0],p[1]-c[1])-r;b=abs(p[2]-c[2])-h
    return np.minimum(np.maximum(a,b),0)+L(np.maximum(a,0),np.maximum(b,0))
def U(*a):
    m=a[0]
    for b in a[1:]: m=np.minimum(m,b)
    return m
def roof(p,c,w,l,h):                   # a ridge along y
    x,y,z=abs(p[0]-c[0]),abs(p[1]-c[1]),p[2]-c[2]
    n=np.hypot(h,w); s=(x*h+z*w-h*w)/n
    return np.maximum(np.maximum(np.maximum(s,-s-.09*1),y-l),-z-.06)
NA=96; SS=3; Z=1.5   # Z: sprite pixels for each unit that racer.c counts in
def C(*v): return np.array(v,A)/255
BLACK=C(34,34,42);TYRE=C(46,46,54);RIM=C(150,154,166);STEEL=C(176,182,196);SMOKE=C(200,200,210)
def tyre(p,x,y,r,w):
    a=L(p[0]-x,p[2]-r)-r;b=abs(p[1]-y)-w
    return np.minimum(np.maximum(a+.05,b+.05),0)+L(np.maximum(a+.05,0),np.maximum(b+.05,0))-.05
def kart(main,stripe,trim):
    o=[]
    add=lambda c,f,e=0:o.append((c,e,f))
    wh=[(-.62,.60,.30,.16),(-.62,-.60,.30,.16),(.72,.56,.24,.12),(.72,-.56,.24,.12)]
    add(TYRE,lambda p:U(*[tyre(p,*w) for w in wh]))
    add(RIM,lambda p:U(*[tyre(p,x,y+np.sign(y)*.02,0,0)+9 if 0 else np.maximum(L(p[0]-x,p[2]-r)-r*.48,abs(p[1]-y)-w-.012) for x,y,r,w in wh]))
    add(main,lambda p:U(box(p,(-.05,0,.25),(.72,.36,.12),.08),box(p,(.78,0,.24),(.34,.24,.10),.09),box(p,(-.12,.46,.28),(.28,.12,.12),.08),box(p,(-.12,-.46,.28),(.28,.12,.12),.08),cap(p,(.35,0,.36),(.95,0,.28),.20,.10)))
    add(stripe,lambda p:U(box(p,(.62,.0,.40),(.42,.055,.12),.05),box(p,(-.55,0,.36),(.10,.20,.08),.04)))
    add(trim,lambda p:U(cap(p,(1.12,-.34,.16),(1.12,.34,.16),.075),box(p,(-.83,0,.24),(.05,.44,.09),.04)))
    add(BLACK,lambda p:U(box(p,(-.42,0,.52),(.07,.25,.24),.05),cap(p,(-.80,.17,.36),(-1.0,.17,.40),.055),cap(p,(-.80,-.17,.36),(-1.0,-.17,.40),.055)))
    add(BLACK,lambda p:(np.sqrt((np.sqrt((p[1])**2+((p[2]-.72)*1.15+(p[0]-.30)*.45)**2)-.17)**2+((p[0]-.30)*.9-(p[2]-.72)*.45)**2)-.034))
    add(C(255,236,150),lambda p:U(ball(p,(1.06,.20,.33),.065),ball(p,(1.06,-.20,.33),.065)),1.1)
    add(C(255,70,50),lambda p:U(box(p,(-.885,.32,.28),(.012,.07,.035)),box(p,(-.885,-.32,.28),(.012,.07,.035))),1.15)
    return o
def nibble():
    o=kart(C(24,158,134),C(240,244,240),C(150,162,190));add=lambda c,f,e=0:o.append((c,e,f))
    c=(-.10,0,.98)
    add(C(250,250,252),lambda p:box(p,c,(.27,.44,.38),.10))
    add(C(250,176,20),lambda p:box(p,(c[0],0,1.30),(.285,.455,.12),.09))
    add(C(50,36,20),lambda p:U(*[box(p,(c[0]-.285,y,1.31),(.012,w,.05)) for y,w in((.28,.025),(.16,.06),(.02,.025),(-.10,.06),(-.25,.025))],*[box(p,(c[0]+.285,y,1.31),(.012,w,.05)) for y,w in((.28,.025),(.16,.06),(.02,.025),(-.10,.06),(-.25,.025))]))
    add(C(26,166,140),lambda p:U(box(p,(c[0]-.36,0,.90),(.12,.26,.24),.09),cap(p,(c[0]-.36,-.2,1.16),(c[0]-.36,.2,1.16),.085)))
    add(C(20,120,104),lambda p:U(box(p,(c[0]-.485,0,.86),(.012,.15,.09),.0),box(p,(c[0],.445,.95),(.06,.012,.27)),box(p,(c[0],-.445,.95),(.06,.012,.27))))
    add(BLACK,lambda p:U(*[ball(p,(c[0]+.268,s*.17,1.02),.05) for s in(1,-1)],box(p,(c[0]+.27,0,.84),(.012,.07,.05),.0),cap(p,(0,.46,.90),(.26,.17,.78),.045),cap(p,(0,-.46,.90),(.26,-.17,.78),.045),ball(p,(.28,.17,.78),.08),ball(p,(.28,-.17,.78),.08)))
    add(C(255,150,150),lambda p:U(*[ball(p,(c[0]+.255,s*.30,.92),.05) for s in(1,-1)]))
    return o
def person(o,shirt,vest,skin):
    add=lambda c,f,e=0:o.append((c,e,f))
    add(shirt,lambda p:U(cap(p,(-.14,0,.45),(-.14,0,.78),.23,.19),cap(p,(-.12,.22,.80),(.24,.16,.72),.075),cap(p,(-.12,-.22,.80),(.24,-.16,.72),.075)))
    add(vest,lambda p:np.maximum(cap(p,(-.16,0,.45),(-.16,0,.78),.245,.205),p[0]+.12))
    add(skin,lambda p:U(ball(p,(-.10,0,1.15),.245),ball(p,(.28,.15,.73),.075),ball(p,(.28,-.15,.73),.075),ball(p,(.13,0,1.13),.055)))
    add(BLACK,lambda p:U(ball(p,(.115,.085,1.20),.032),ball(p,(.115,-.085,1.20),.032)))
    return add
def telegraph():
    o=kart(C(206,36,40),C(255,226,120),C(190,196,206));add=person(o,C(238,232,216),C(120,74,38),C(244,196,160))
    add(C(236,238,244),lambda p:U(np.maximum(ball(p,(-.14,0,1.20),.262),-(p[2]-1.12)*0-(.02-p[0])*.0+p[0]-.06),cap(p,(.13,.02,1.07),(.10,.17,1.04),.045,.03),cap(p,(.13,-.02,1.07),(.10,-.17,1.04),.045,.03)))
    ring=lambda p:np.sqrt((np.sqrt(p[1]**2+(p[2]-1.17)**2)-.285)**2+(p[0]+.10)**2)-.032
    add(C(222,166,52),lambda p:U(np.maximum(ring(p),1.15-p[2]),*[np.maximum(L(p[0]+.10,p[2]-1.15)-.12,abs(p[1]-s*.285)-.055) for s in(1,-1)]))
    add(C(226,172,60),lambda p:U(box(p,(.80,0,.43),(.16,.10,.02)),cap(p,(.70,0,.50),(.94,0,.50),.026),cyl(p,(.94,0,.54),.06,.02)))
    return o
def fieldday():
    o=kart(C(120,58,190),C(214,190,255),C(176,182,196));add=person(o,C(112,132,74),C(150,104,56),C(250,204,172))
    add(C(104,60,38),lambda p:U(np.maximum(ball(p,(-.15,0,1.17),.265),p[0]-.02),cap(p,(-.36,0,1.12),(-.52,.03,.86),.10,.05)))
    add(C(116,138,66),lambda p:U(cyl(p,(-.10,0,1.27),.40,.018),cap(p,(-.10,0,1.28),(-.10,0,1.38),.225,.19)))
    add(C(78,94,44),lambda p:cyl(p,(-.10,0,1.31),.245,.028))
    add(C(196,160,104),lambda p:np.maximum(L(p[0]+.46,p[2]-.80)-.11,abs(p[1])-.24)+.0)
    add(STEEL,lambda p:U(cap(p,(-.72,-.36,.38),(-.80,-.36,2.15),.022,.016),cyl(p,(-.72,-.36,.40),.05,.06)))
    return o
KARTS=[nibble,telegraph,fieldday]
def tree():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    def cone(p,z,r,h):
        q=L(p[0],p[1]);return np.maximum((q*h+(p[2]-z)*r-h*r)/np.hypot(h,r),-(p[2]-z))
    add(C(104,70,44),lambda p:cap(p,(0,0,0),(0,0,.6),.11,.09))
    add(C(38,124,66),lambda p:U(*[cone(p,.35+.55*k,.80-.17*k,1.0-.08*k) for k in range(4)]))
    return o
def bush():
    o=[];o.append((C(64,158,62),0,lambda p:U(ball(p,(0,0,.35),.42),ball(p,(.1,.45,.28),.33),ball(p,(-.05,-.46,.26),.32),ball(p,(.0,.12,.62),.28))))
    o.append((C(255,240,120),0,lambda p:U(*[ball(p,(x,y,z),.05) for x,y,z in((-.36,.18,.5),(-.40,-.08,.3),(-.33,-.48,.40),(-.28,.5,.48),(-.22,.1,.82))])));return o
def mast():
    o=[];w=lambda z:.46-.09*z;legs=[(-1,-1),(1,-1),(1,1),(-1,1)]
    def part(lo):
        def f(p):
            r=[]
            for i in range(4):
                a,b=legs[i],legs[(i+1)%4]
                r.append(cap(p,(a[0]*w(0),a[1]*w(0),0),(a[0]*w(4.2),a[1]*w(4.2),4.2),.045))
                for k in range(5):
                    z0,z1=k*.84,(k+1)*.84;s,t=(a,b) if k%2 else (b,a)
                    r.append(cap(p,(s[0]*w(z0),s[1]*w(z0),z0),(t[0]*w(z1),t[1]*w(z1),z1),.032))
            band=((p[2]/.84).astype(int)%2)==lo
            return np.where(band,U(*r),9)
        return f
    o.append((C(222,52,44),0,part(0)));o.append((C(240,240,244),0,part(1)))
    o.append((C(190,196,206),0,lambda p:U(cap(p,(0,0,4.1),(0,0,4.75),.04),cap(p,(0,-.85,4.5),(0,.85,4.5),.03),*[cap(p,(0,y,4.5-q),(0,y,4.5+q),.026) for y,q in((-.82,.30),(-.45,.26),(-.1,.24),(.28,.21),(.6,.18),(.83,.15))])))
    o.append((C(255,60,40),1.3,lambda p:ball(p,(0,0,4.82),.07)));return o
def coin(i):
    a=i*np.pi/8
    def r(p): return (np.cos(a)*p[0]+np.sin(a)*p[1],-np.sin(a)*p[0]+np.cos(a)*p[1],p[2]-.6)
    def disc(p,R,t): q=r(p);return np.maximum(L(q[1],q[2])-R,abs(q[0])-t)
    def ant(p):
        q=r(p);y,z=abs(q[1]),q[2]
        m=U(np.maximum(L(y,z+.30)*0+abs(y-(.06-.22*(z-.05)).clip(.02))-.028,abs(z+.12)-.20),np.maximum(abs(L(y,z-.10)-.16)-.028,.5*y*0+abs(z-.10)-y*.9),np.maximum(abs(L(y,z-.10)-.27)-.028,abs(z-.10)-y*.9))
        return np.maximum(m,abs(q[0])-.10)
    return [(C(255,206,40),.0,lambda p:disc(p,.52,.07)),(C(214,140,12),0,lambda p:np.maximum(disc(p,.56,.085),.46-L(r(p)[1],r(p)[2]))),(C(150,90,0),0,ant)]
def hut():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(206,170,124),lambda p:box(p,(0,0,.62),(.85,1.2,.62)))
    add(C(150,112,76),lambda p:np.where((p[2]*6)%1<.16,box(p,(0,0,.62),(.858,1.208,.62)),9))
    add(C(206,60,48),lambda p:roof(p,(0,0,1.2),1.1,1.42,.72))
    add(C(206,170,124),lambda p:np.maximum(np.maximum((abs(p[0])*.6+(p[2]-1.2)*.8-.50),abs(p[1])-1.19),1.1-p[2]))
    add(C(96,60,38),lambda p:box(p,(-.86,.55,.48),(.03,.24,.48)))
    add(C(190,232,255),lambda p:U(box(p,(-.86,-.45,.74),(.03,.32,.22)),box(p,(0,-1.21,.74),(.28,.03,.22))),.9)
    add(C(250,250,250),lambda p:U(box(p,(-.88,-.45,.74),(.03,.025,.24)),box(p,(-.88,-.45,.74),(.03,.34,.02)),box(p,(-.88,-.45,.48),(.06,.38,.03))))
    add(C(170,178,190),lambda p:U(cap(p,(0,.6,1.8),(0,.6,3.0),.035),cap(p,(0,-.25,2.9),(0,1.45,2.9),.03),*[cap(p,(0,y,2.9-q),(0,y,2.9+q),.024) for y,q in((-.22,.34),(.15,.30),(.55,.27),(.95,.24),(1.4,.2))]))
    return o
def tent():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    def t(p,w,h,l): return np.maximum(np.maximum((abs(p[1])*h+p[2]*w-h*w)/np.hypot(h,w),abs(p[0])-l),-p[2])
    add(C(244,150,40),lambda p:np.maximum(t(p,1.1,1.25,.9),-np.maximum(t(p,.62,.95,2),p[0]+.4)))
    add(C(120,60,20),lambda p:np.maximum(t(p,1.02,1.17,.8),p[0]*0+(-.35-p[0])))
    add(C(140,100,64),lambda p:U(box(p,(-1.15,.95,.42),(.25,.42,.03)),cap(p,(-1.3,.65,0),(-1.3,.65,.42),.03),cap(p,(-1.3,1.25,0),(-1.3,1.25,.42),.03)))
    add(C(52,56,66),lambda p:U(box(p,(-1.15,.95,.56),(.16,.22,.10),.02)))
    add(C(120,236,255),lambda p:box(p,(-1.315,.99,.58),(.012,.10,.05)),1.2)
    add(C(190,196,206),lambda p:cap(p,(-.2,-1.25,0),(-.2,-1.25,2.5),.028,.018))
    return o
def palm():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    tr_=[(0,0,0),(.06,.10,.8),(.10,.28,1.6),(.10,.52,2.3)]
    add(C(168,128,84),lambda p:U(*[cap(p,tr_[i],tr_[i+1],.12-.02*i,.10-.02*i) for i in range(3)]))
    add(C(120,88,56),lambda p:np.where((p[2]*5)%1<.18,U(*[cap(p,tr_[i],tr_[i+1],.13-.02*i,.11-.02*i) for i in range(3)]),9))
    def leaf(p):
        r=[]
        for k in range(9):
            t=k*2*np.pi/9+.2;c,s=np.cos(t),np.sin(t)
            a_=(.10,.52,2.34);b_=(.10+.55*c,.52+.55*s,2.55);d_=(.10+1.12*c,.52+1.12*s,2.02+.10*(k%2))
            r+=[cap(p,a_,b_,.05,.11),cap(p,b_,d_,.11,.02)]
        return U(*r)
    add(C(62,160,70),leaf)
    add(C(110,70,40),lambda p:U(*[ball(p,(.10+.14*np.cos(t),.52+.14*np.sin(t),2.24),.095) for t in(0,2.1,4.2)]))
    return o
def parasol():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    top=lambda p,k:np.where(((np.arctan2(p[1],p[0])/(np.pi/4))%2).astype(int)==k,np.maximum(abs(ball(p,(0,0,.62),1.02))-.03,1.12-p[2]),9)
    add(C(240,240,236),lambda p:cap(p,(0,0,0),(0,0,1.7),.035))
    add(C(236,66,60),lambda p:top(p,0));add(C(250,250,250),lambda p:top(p,1))
    add(C(70,150,220),lambda p:U(box(p,(-.5,.55,.22),(.55,.2,.04),.02),box(p,(.12,.55,.42),(.04,.2,.22),.02,0)))
    add(C(150,106,66),lambda p:U(box(p,(-.45,-.6,.32),(.26,.3,.03)),cap(p,(-.45,-.6,0),(-.45,-.6,.3),.05)))
    add(C(44,48,58),lambda p:U(box(p,(-.45,-.6,.45),(.13,.2,.10),.02),cap(p,(-.45,-.42,.5),(-.45,-.42,1.0),.015)))
    return o
def cactus():
    o=[];g=C(74,142,84)
    o.append((g,0,lambda p:U(cap(p,(0,0,0),(0,0,1.75),.22,.20),cap(p,(0,.2,.75),(0,.58,.80),.13),cap(p,(0,.58,.80),(0,.60,1.35),.13),cap(p,(0,-.2,.55),(0,-.52,.60),.12),cap(p,(0,-.52,.60),(0,-.54,1.0),.12))))
    o.append((C(52,108,66),0,lambda p:np.where((np.arctan2(p[1],p[0])*3.2)%1<.16,cap(p,(0,0,0),(0,0,1.75),.226,.206),9)))
    o.append((C(250,120,150),0,lambda p:U(ball(p,(0,.02,1.97),.07),ball(p,(0,.60,1.50),.055))));return o
def rock():
    def f(p):
        n=.06*np.sin(p[0]*7+1)*np.sin(p[1]*6)*np.sin(p[2]*8+2)
        return U(box(p,(0,0,.28),(.50,.62,.34),.22,.4),box(p,(.1,.62,.16),(.3,.3,.2),.16,-.3),box(p,(0,-.5,.14),(.28,.34,.2),.14,.2))+n
    return [(C(196,122,84),0,f),(C(160,92,66),0,lambda p:np.where((p[2]*4.2+.2*np.sin(p[1]*4))%1<.22,f(p)-.012,9))]
def dish():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    d=np.array([-.62,.25,.74]);d/=np.linalg.norm(d);c=np.array([0,0,2.1])
    def bowl(p):
        q=[p[i]-c[i] for i in range(3)];h=sum(q[i]*d[i] for i in range(3));r_=np.sqrt(np.maximum(sum(x*x for x in q)-h*h,0))
        return np.maximum((abs(h-.30*r_*r_)-.04)/np.sqrt(1+.36*r_*r_),r_-1.42)
    add(C(244,244,248),bowl)
    e=c+d*1.35
    add(C(150,158,172),lambda p:U(*[cap(p,tuple(c+np.array(v)),tuple(e),.028) for v in((0,1.2,.55),(0,-1.2,.2),(-.5,0,1.1))]))
    add(C(220,60,50),lambda p:ball(p,tuple(e),.13))
    add(C(176,182,194),lambda p:U(cap(p,(0,0,1.0),(.05,0,1.95),.20,.16),*[cap(p,(.75*x,.75*y,0),(0,0,1.15),.07) for x,y in((1,1),(1,-1),(-1,1),(-1,-1))]))
    add(C(206,200,190),lambda p:box(p,(.2,1.05,.28),(.36,.32,.28),.02));add(C(90,60,44),lambda p:box(p,(-.17,1.05,.22),(.02,.1,.2)))
    return o
def snowpine():
    o=[]
    def cone(p,z,r,h):
        q=L(p[0],p[1]);return np.maximum((q*h+(p[2]-z)*r-h*r)/np.hypot(h,r),-(p[2]-z))
    t=lambda p:U(*[cone(p,.35+.55*k,.80-.17*k,1.0-.08*k) for k in range(4)])
    o.append((C(96,70,52),0,lambda p:cap(p,(0,0,0),(0,0,.6),.11,.09)));o.append((C(52,104,92),0,t))
    def cap_(p):
        w=.05*np.sin(np.arctan2(p[1],p[0])*7)
        return U(*[np.maximum(cone(p,.35+.55*k,.82-.17*k,1.0-.08*k)-.012,(.35+.55*k+.34+w)-p[2]) for k in range(4)])
    o.append((C(246,250,255),0,cap_));return o
def igloo():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    def s(p): return U(ball(p,(0,0,0),1.0),np.maximum(L(p[1],p[2])-.46,abs(p[0]+1.0)-.35))
    add(C(232,242,252),lambda p:np.maximum(s(p),-p[2]))
    def seam(p):
        z=(p[2]*3.6)%1;a_=(np.arctan2(p[1],p[0])/(np.pi/7)+.5*((p[2]*3.6).astype(int)%2))%1
        return np.where((z<.09)|(a_<.07),np.maximum(s(p)-.008,-p[2]),9)
    add(C(168,196,224),seam)
    add(C(30,44,70),lambda p:np.maximum(L(p[1],p[2])-.32,abs(p[0]+1.35)-.03))
    add(C(255,190,90),lambda p:np.maximum(L(p[1]-.04,p[2]-.1)-.12,abs(p[0]+1.36)-.035),1.1)
    add(C(190,196,206),lambda p:U(cap(p,(.1,.3,.9),(.1,.3,2.3),.03),*[cap(p,(.1,.3-q,z),(.1,.3+q,z),.022) for z,q in((2.25,.30),(2.0,.36),(1.75,.42))]))
    return o
def penguin():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(36,40,54),lambda p:U(cap(p,(0,0,.42),(0,0,.95),.36,.25),ball(p,(0,0,1.26),.25),cap(p,(0,.34,.92),(-.12,.56,.48),.075,.05),cap(p,(0,-.34,.92),(-.02,-.62,.95),.075,.05)))
    add(C(250,250,252),lambda p:U(cap(p,(-.15,0,.42),(-.12,0,.92),.28,.18),ball(p,(-.13,.09,1.28),.15),ball(p,(-.13,-.09,1.28),.15)))
    add(C(255,160,40),lambda p:U(cap(p,(-.22,0,1.22),(-.42,0,1.19),.07,.02),cap(p,(-.1,.15,.04),(-.32,.18,.03),.08),cap(p,(-.1,-.15,.04),(-.32,-.18,.03),.08)))
    add(C(20,20,28),lambda p:U(ball(p,(-.27,.10,1.31),.038),ball(p,(-.27,-.10,1.31),.038)))
    add(C(224,60,56),lambda p:U(np.maximum(abs(L(p[0],p[1])-.26)-.05,abs(p[2]-1.05)-.06),cap(p,(-.26,.1,1.0),(-.30,.14,.72),.05)))
    return o
def lander():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(226,172,66),lambda p:np.maximum(box(p,(0,0,.85),(.72,.72,.30),.05),(abs(p[0])+abs(p[1]))-1.08))
    add(C(206,210,220),lambda p:U(box(p,(0,0,1.55),(.46,.50,.40),.16),cap(p,(-.30,0,1.95),(-.30,0,2.15),.16),cap(p,(0,0,.45),(0,0,.6),.30,.12)))
    add(C(40,46,62),lambda p:U(box(p,(-.50,.22,1.62),(.04,.12,.12),.02),box(p,(-.50,-.22,1.62),(.04,.12,.12),.02),box(p,(-.50,0,1.25),(.05,.16,.16),.02)))
    leg=lambda x,y:(lambda p:U(cap(p,(.62*x,.62*y,.95),(1.15*x,1.15*y,.08),.045),cap(p,(.5*x,.5*y,.58),(1.05*x,1.05*y,.22),.035),cyl(p,(1.18*x,1.18*y,.04),.17,.03)))
    add(C(232,190,90),lambda p:U(*[leg(x,y)(p) for x,y in((1,0),(-1,0),(0,1),(0,-1))]))
    add(C(240,240,246),lambda p:U(np.maximum(abs(ball(p,(.2,.62,2.35),.34))-.03,-(p[1]-.55)),cap(p,(.2,.3,1.9),(.2,.62,2.1),.03),cap(p,(.1,-.4,1.9),(.1,-.4,2.6),.018)))
    return o
def moonrock():
    return [(C(176,176,184),0,rock()[0][2]),(C(120,120,130),0,rock()[1][2])]
def dome():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(236,238,244),lambda p:np.maximum(U(ball(p,(0,0,0),1.05),ball(p,(.1,1.25,-.1),.72),cap(p,(0,0,.28),(0,1.3,.28),.34)),-p[2]))
    add(C(120,206,255),lambda p:np.maximum(np.where((np.arctan2(p[1],-p[0])*4.5)%1<.62,abs(ball(p,(0,0,0),1.06))-.02,9),abs(p[2]-.52)-.15),.9)
    add(C(226,60,52),lambda p:U(np.maximum(abs(ball(p,(0,0,0),1.05))-.03,abs(p[2]-.85)-.03),box(p,(-.86,1.2,.18),(.12,.16,.2),.02)))
    add(C(200,204,214),lambda p:cap(p,(0,.2,1.0),(0,.2,1.5),.05))
    d=np.array([-.5,.3,.8]);d/=np.linalg.norm(d);c=np.array([0,.2,1.55])
    def bowl(p):
        q=[p[i]-c[i] for i in range(3)];h=sum(q[i]*d[i] for i in range(3));r_=np.sqrt(np.maximum(sum(x*x for x in q)-h*h,0))
        return np.maximum((abs(h-.6*r_*r_)-.035)/np.sqrt(1+1.44*r_*r_),r_-.52)
    add(C(250,250,252),bowl);add(C(226,60,52),lambda p:ball(p,tuple(c+d*.5),.06))
    return o
def astronaut():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(240,240,244),lambda p:U(cap(p,(0,0,.62),(0,0,.95),.22,.20),ball(p,(0,0,1.30),.235),cap(p,(0,.13,.55),(0,.15,.12),.11),cap(p,(0,-.13,.55),(0,-.15,.12),.11),cap(p,(0,.24,1.0),(-.1,.48,1.36),.085),cap(p,(0,-.24,1.0),(-.14,-.36,.68),.085)))
    add(C(196,200,210),lambda p:U(box(p,(.24,0,.95),(.12,.2,.28),.05),cap(p,(0,.15,.10),(-.07,.15,.07),.12),cap(p,(0,-.15,.10),(-.07,-.15,.07),.12)))
    add(C(236,170,50),lambda p:np.maximum(ball(p,(-.04,0,1.31),.215),p[0]+.10))
    add(C(220,50,44),lambda p:U(box(p,(-.2,.06,.95),(.04,.06,.045),.01),np.maximum(abs(L(p[0]+.05,p[1]-.36,p[2]-1.18)-.10)-.02,-9)+9))
    add(C(50,54,64),lambda p:U(box(p,(-.12,.52,1.52),(.05,.06,.11),.015),cap(p,(-.12,.55,1.6),(-.12,.55,1.95),.016)))
    return o
def _tower(w,d,h,wall,seed,roofcol):
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    b=lambda p,g=0:box(p,(0,0,h/2),(d+g,w+g,h/2+g))
    add(wall,lambda p:b(p))
    def win(p,k):
        u=np.where(abs(abs(p[0])-d)<abs(abs(p[1])-w),p[1]+9,p[0]+9.13);f,g=(u*3.6)%1,(p[2]*3.2)%1
        i=np.floor(u*3.6)*7+np.floor(p[2]*3.2)*13+seed;v=np.sin(i*12.9898)*43758.5453;v=v-np.floor(v)
        ok=(f>.24)&(f<.80)&(g>.25)&(g<.80)&(p[2]>.35)&(p[2]<h-.15)
        kind=np.where(v<.40,0,np.where(v<.72,1,2))
        return np.where(ok&(kind==k),b(p,.012),9)
    add(C(34,40,66),lambda p:win(p,0));add(C(255,214,120),lambda p:win(p,1),1.05);add(C(150,214,255),lambda p:win(p,2),.8)
    add(roofcol,lambda p:U(box(p,(0,0,h+.05),(d+.06,w+.06,.06)),box(p,(d*.3,-w*.3,h+.22),(d*.3,w*.3,.16))))
    return o,add
def tower():
    o,add=_tower(.95,.8,5.6,C(108,104,140),3,C(70,68,96))
    add(C(210,60,56),lambda p:U(cap(p,(0,.3,5.6),(0,.3,7.0),.05),cap(p,(0,-.15,6.6),(0,.75,6.6),.03),*[cap(p,(0,.3+q,6.45),(0,.3+q,6.75),.025) for q in(-.42,-.2,0,.2,.42)]));add(C(255,60,40),lambda p:ball(p,(0,.3,7.05),.09),1.3)
    return o
def block():
    o,add=_tower(1.35,1.0,2.9,C(150,104,96),11,C(92,66,66))
    add(C(255,70,170),lambda p:U(box(p,(-1.06,0,2.35),(.03,1.0,.05)),box(p,(-1.06,0,1.75),(.03,1.0,.05)),box(p,(-1.06,1.0,2.05),(.03,.05,.33)),box(p,(-1.06,-1.0,2.05),(.03,.05,.33))),1.2)
    # CQ in neon, read from the street: y runs to the left
    cq=lambda p,y:np.maximum(abs(L(p[1]-y,p[2]-2.05)-.18)-.045,abs(p[0]+1.07)-.03)
    add(C(90,240,255),lambda p:U(np.maximum(cq(p,.42),(p[1]-.42)*-1-.11),cq(p,-.35),cap(p,(-1.07,-.42,1.98),(-1.07,-.60,1.84),.04)),1.2)
    add(C(50,40,56),lambda p:box(p,(-1.02,0,2.05),(.02,1.0,.33)))
    return o
def lamp():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(96,100,120),lambda p:U(cap(p,(0,0,0),(0,0,2.5),.05,.035),cap(p,(0,0,2.5),(0,.5,2.68),.035),cyl(p,(0,0,.1),.10,.1)))
    add(C(255,232,160),lambda p:box(p,(0,.56,2.63),(.09,.2,.05),.03),1.25);return o
def sat():
    o=[];add=lambda c,f,e=0:o.append((c,e,f));z=1.2
    add(C(230,180,70),lambda p:box(p,(0,0,z),(.30,.30,.42),.03))
    add(C(40,70,170),lambda p:U(box(p,(0,1.05,z),(.03,.62,.34)),box(p,(0,-1.05,z),(.03,.62,.34))))
    add(C(200,214,240),lambda p:np.where(((p[1]*5)%1<.12)|(((p[2]-z)*5)%1<.12),U(box(p,(0,1.05,z),(.04,.63,.35)),box(p,(0,-1.05,z),(.04,.63,.35))),9))
    add(C(236,236,244),lambda p:U(cap(p,(0,-.45,z),(0,.45,z),.04),cap(p,(0,.15,z+.4),(-.2,.3,z+1.0),.02),cap(p,(0,-.15,z+.4),(-.2,-.3,z+1.0),.02),np.maximum(abs(ball(p,(-.45,0,z-.1),.28))-.025,p[0]+.42)))
    add(C(255,60,40),lambda p:ball(p,(-.2,.3,z+1.02),.05),1.3);return o
def balloon():
    o=[];add=lambda c,f,e=0:o.append((c,e,f))
    add(C(250,250,252),lambda p:U(ball(p,(0,0,2.1),.80),cap(p,(0,0,1.75),(0,0,1.18),.58,.08)))
    add(C(230,60,60),lambda p:np.where(abs(p[2]-2.1)<.16,U(ball(p,(0,0,2.1),.815)),9))
    add(C(180,184,196),lambda p:cap(p,(0,0,1.15),(0,0,.45),.014))
    add(C(60,66,80),lambda p:U(box(p,(0,0,.38),(.12,.14,.10),.02),cap(p,(0,0,.3),(0,0,-.1),.012)));add(C(90,255,130),lambda p:ball(p,(-.13,0,.38),.035),1.3)
    return o
def tyres():
    tp=lambda p,y,z:np.maximum(np.maximum(abs(L(p[0],p[1]-y)-.20)-.11,abs(p[2]-z)-.10),-9)
    red=lambda k:(lambda p:U(*[tp(p,(i-2)*.64+(.32 if z else 0),.11+.22*z) for z in range(3) for i in range(5-(z%2)) if (i+z)%2==k]))
    return [(C(224,44,44),0,red(0)),(C(244,244,246),0,red(1))]
def post():                             # an arrow board for the sharp corners
    return [(C(120,90,60),0,lambda p:U(cap(p,(0,.4,0),(0,.4,.8),.05),cap(p,(0,-.4,0),(0,-.4,.8),.05))),(C(250,250,250),0,lambda p:box(p,(0,0,.85),(.04,.75,.28),.03)),
            (C(220,30,36),0,lambda p:np.maximum(abs(((abs(p[2]-.85)+p[1]*1.0+5.1)%.5)-.25)-.125,box(p,(0,0,.85),(.07,.70,.23))))]
def render(a):
    ob,phi,w,h,scale,cz,el=a;w=int(w*Z);h=int(h*Z);scale*=Z
    W,H=w*SS,h*SS;o_=eval(ob)()if'('not in ob else eval(ob)
    c,s=np.cos(el),np.sin(el);d=np.array([np.cos(phi)*c,np.sin(phi)*c,-s],A);r=np.array([np.sin(phi),-np.cos(phi),0],A);u=np.cross(r,d)
    i,j=np.meshgrid((np.arange(W)+.5)/SS-w/2,(np.arange(H)+.5)/SS-h/2)
    o=(np.array([0,0,cz],A)[:,None]+r[:,None]*(i.ravel()/scale)-u[:,None]*(j.ravel()/scale)-d[:,None]*7).astype(A)
    f=lambda p:U(*[q[2](p) for q in o_])
    t=np.full(o.shape[1],3.,A);act=np.arange(len(t));hit=np.zeros(len(t),bool)
    for _ in range(80):
        x=f(o[:,act]+d[:,None]*t[act]);t[act]+=x*.8;g=x<.006;hit[act[g]]=1;act=act[~g&(t[act]<12)]
        if not len(act):break
    p=(o+d[:,None]*t)[:,hit];out=np.zeros((W*H,4));
    if p.shape[1]:
        D=np.stack([q[2](p) for q in o_]);k=D.argmin(0);n=np.zeros_like(p)
        for ax in range(3):
            e=np.zeros((3,1),A);e[ax]=.012;n[ax]=f(p+e)-f(p-e)
        n/=np.maximum(L(*n),1e-6)
        l=-d*.55+r*-.45+np.array([0,0,1.0],A);l/=np.linalg.norm(l)
        occ=np.clip(f(p+n*.16)/.16,0,1)*.45+.55
        col=np.array([q[0] for q in o_])[k].T;em=np.array([q[1] for q in o_])[k]
        lit=(.62+.14*n[2])*occ+.62*np.maximum((l@n),0);spec=np.maximum((l-d)/np.linalg.norm(l-d)@n,0)**24*.22
        x=np.where(em>0,col*em,col*lit*(1.25 if ob.startswith('coin') else 1)+spec);out[hit,:3]=np.clip(x,0,1).T;out[hit,3]=1
    m=out.reshape(h,SS,w,SS,4).sum((1,3));al=m[...,3]/SS**2;rgb=m[...,:3]/np.maximum(m[...,3:],1)
    al=al>.42
    if ob in('nibble','telegraph','fieldday') or ob.startswith('coin'):       # a dark outline, as in the title picture
        for di in(((0,1),(1,0),(0,-1),(-1,0)),((0,1),(1,0))):
            e=np.zeros_like(al)
            for dy,dx in di: e|=np.roll(al,(dy,dx),(0,1))
            e&=~al;rgb[e]=C(22,20,34);al|=e
    return rgb,al
def pack(rgb,al):
    q=np.round(rgb*[31,63,31]).astype(np.uint16);v=(q[...,0]<<11)|(q[...,1]<<5)|q[...,2];v[v==0x0020]=0;v[~al]=0x0020;return v
HERE=os.path.dirname(os.path.abspath(__file__))
if __name__=='__main__':
    OUT=sys.argv[1] if len(sys.argv)>1 else HERE+'/..'
    KW=72;jobs=[(k.__name__,2*np.pi*i/NA,KW,KW,26.5,.86,.33) for k in KARTS for i in range(NA)]
    jobs+=[('tree',0,48,72,25,1.38,.12),('bush',0,48,32,27,.46,.15),('mast',.5,64,128,25.,2.42,.06)]+[('coin(%d)'%i,0,32,32,26,.6,.0) for i in range(8)]+[('post',0,48,32,26,.55,.05),('hut',.55,96,96,24.,1.5,.16),('tent',.35,80,72,24.,1.1,.16),('tyres',0,80,32,26,.40,.14)]
    more=[('palm',.3,80,96,24,1.75,.10),('parasol',.2,72,56,24,.95,.16),('cactus',.25,48,64,24,1.1,.12),('rock',.3,56,40,26,.45,.18),('dish',.0,96,112,24,1.95,.10),('snowpine',0,48,72,25,1.38,.12),('igloo',.35,80,72,24,1.1,.16),('penguin',.35,40,48,24,.82,.12)];jobs+=more
    far=[('lander',.35,96,96,24,1.25,.12),('moonrock',.3,56,40,26,.45,.18),('dome',.2,104,64,24,.95,.14),('astronaut',.3,40,56,24,.95,.10),('tower',.30,72,184,23,3.5,.04),('block',.22,96,96,24,1.6,.06),('lamp',-.2,40,72,24,1.35,.05),('sat',.5,96,72,24,1.35,.10),('balloon',.2,56,88,24,1.35,.05)];jobs+=far
    with Pool() as P: R=P.map(render,jobs,1)
    t=Image.open(HERE+'/../assets/racer-title.png').convert('RGB')
    T=np.zeros((128,160,3));T[4:124]=np.asarray(t)/255.;R.insert(3*NA+12,(R[3*NA+11][0][:,::-1],R[3*NA+11][1][:,::-1]));names=['S_KART','S_TREE','S_BUSH','S_MAST','S_COIN','S_POST','S_POST_R','S_HUT','S_TENT','S_TYRES','S_PALM','S_PARASOL','S_CACTUS','S_ROCK','S_DISH','S_SNOWPINE','S_IGLOO','S_PENGUIN','S_LANDER','S_MOONROCK','S_DOME','S_ASTRONAUT','S_TOWER','S_BLOCK','S_LAMP','S_SAT','S_BALLOON','S_TITLE']
    idx=[0]+[3*NA+q for q in [0,1,2,3]+list(range(11,34))];R.append((T,np.ones((128,160),bool)))
    # palettes: one for each driver, one for the rest, one for the title
    grp=[g for g in range(3) for _ in range(NA)]+[3]*(len(R)-3*NA-1-len(more)-len(far))+[4]*len(more)+[5]*len(far)+[6]
    off=0;tab=[];b=b'';pal=[]
    for g in range(7):
        px=np.concatenate([R[n][0][R[n][1]] for n in range(len(R)) if grp[n]==g])
        im=Image.fromarray((np.clip(px,0,1)*255).astype(np.uint8)[None]).quantize(255,Image.MAXCOVERAGE if g==6 else Image.MEDIANCUT,4,dither=0)
        pl=np.array(im.getpalette()+[0]*765)[:765].reshape(255,3);pal.append(pl);q=np.asarray(im)[0]+1;at=0
        for n in range(len(R)):
            if grp[n]!=g: continue
            m=R[n][1];v=np.zeros(m.shape,np.uint8);c=int(m.sum());v[m]=q[at:at+c];at+=c;tab.append((v.shape[1],v.shape[0],off,g));off+=v.size;b+=v.tobytes()
    open(OUT+'/racer_assets.bin','wb').write(b)
    open(OUT+'/racer_assets.h','w').write('/* made by dev/racer_assets.py */\n#define KART_ANGLES %d\n#define SPR_Z 1.5f\nenum { %s };\nstatic const struct { short w, h; int at, pal; } spr[] = {\n%s};\n'%(NA,', '.join('%s = %d'%x for x in zip(names,idx)),''.join('    { %d, %d, %d, %d },\n'%x for x in tab))+'static const unsigned char spr_pal[7][256][3] = {\n'+''.join('{ {0,0,0},'+','.join('{%d,%d,%d}'%tuple(c) for c in p)+' },\n' for p in pal)+'};\n')
    Q=int(72*Z);S=Image.new('RGB',(Q*12,Q*6+1100),(96,160,96));y=0
    def put(i,x,y): Image.fromarray((np.clip(R[i][0],0,1)*255).astype(np.uint8)),S.paste(Image.fromarray((np.clip(R[i][0],0,1)*255).astype(np.uint8)),(x,y),Image.fromarray((R[i][1]*255).astype(np.uint8)))
    for i in range(0,3*NA,NA//24): put(i,(i*24//NA%12)*Q,(i*24//NA//12)*Q)
    x=0
    y=Q*6
    for i in [3*NA,3*NA+1,3*NA+2,3*NA+3]+list(range(3*NA+11,3*NA+33)):
        if x+R[i][0].shape[1]>Q*12: x=0;y+=290
        put(i,x,y);x+=R[i][0].shape[1]+2
    len(sys.argv)>1 and S.save(OUT+'/sheet.png');print(len(b),'bytes')
