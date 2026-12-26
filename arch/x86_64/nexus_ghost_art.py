"""Regenerate the small Ghost Live sprite sheet. Only the artist needs numpy and Pillow."""
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

W, H = 640, 122
CARD, FIELD = '#22283b', '#161d30'
MINT, GLYPH = '#8cf9df', '#e6edff'


def color(hex_value):
    return np.array(tuple(bytes.fromhex(hex_value[1:])), dtype=float)


def image(rgb):
    return Image.fromarray(np.clip(rgb, 0, 255).astype('uint8'))


def plate(w, h, radius, mini=False):
    y, x = np.mgrid[:h, :w] + .5
    u, v = x / w, y / h
    a, b = np.abs(x - w/2) - w/2 + radius, np.abs(y - h/2) - h/2 + radius
    d = radius - np.hypot(np.maximum(a, 0), np.maximum(b, 0)) - np.minimum(np.maximum(a, b), 0)
    rgb = np.zeros((h, w, 3)) + color(CARD)
    rgb += (np.exp(-x / 90) * np.exp(-y / 42))[..., None] * [0, 42, 46]
    rgb += (np.exp(-(w-x) / 130) * np.exp(-(h-y) / 38))[..., None] * [28, 9, 47]
    rgb += (np.exp(-d.clip(0) / 6) * (.38 + (1-v)**5))[..., None] * [29, 32, 43]
    # A continuous cut-glass rim, with a fine second reflection under the top edge.
    shine = .23 + .53*(1-v)**4 + .19*np.cos(9*u + v*3)**8
    rim = (np.clip(1.54-np.abs(d-.18), 0, 1) * shine)[..., None]
    rgb = rgb*(1-rim) + rim*([184, 231, 255] + u[...,None]*[52,-35,0])
    rgb += (np.exp(-((d-2.25)/.65)**2) * (1-v)**4)[..., None] * 40
    if not mini:
        # Keep the centre of the entry a constant colour behind native editable text.
        a, b = np.abs(x-w/2) - w/2 + 15+21, np.abs(y-82) - 26+21
        edge = 21 - np.hypot(np.maximum(a, 0), np.maximum(b, 0)) - np.minimum(np.maximum(a, b), 0)
        blend = np.clip(edge+.5, 0, 1)[...,None]
        rgb = rgb*(1-blend) + color(FIELD)*blend
        rgb += (np.clip(1-np.abs(edge-.6), 0, 1)*(.45+np.abs(u-.5)))[...,None]*[59,66,86]
    return image(rgb)


def orb():
    # Radial refraction with three curved bands and small specular lights.
    s = 5
    y, x = (np.mgrid[:44*s, :44*s] + .5 - 22*s) / (s*17.25)
    r, theta = np.hypot(x, y), np.arctan2(y, x)
    z = np.sqrt(np.maximum(0, 1-r*r))
    hue = np.clip(.5 + .45*x + .32*y + .32*np.sin(theta*2+3*z), 0, 1)[..., None]
    cool = np.array([20, 233, 217])*(1-hue) + np.array([149, 109, 255])*hue
    rgb = [18, 29, 54] + cool*(.15+.70*r**3)[..., None]
    for shift, power in ((0, .8), (1.8,.44), (3.5,.57)):
        band = y*np.cos(shift)+x*np.sin(shift)+.51*np.cos(4*z+shift)+.17*x
        rgb += np.exp(-(band/.11)**2)[...,None] * (r**1.8)[...,None] * cool * power
    rgb += np.exp(-((r-.95)/.038)**2)[..., None]*[105,155,159]
    for a,b,c,p in [(-.40,-.64,.15,217),(-.65,-.33,.22,75),(.46,.68,.14,162)]:
        rgb += np.exp(-((x-a)**2+(y-b)**2)/c**2)[...,None]*p
    for a in (-.218,.218):
        eye = np.hypot(x-a, np.maximum(0, np.abs(y+.018)-.092))
        rgb += np.exp(-(eye/.17)**2)[...,None]*[41,90,90]
        rgb[eye<.082] = [243,255,255]
    out = image(rgb).convert('RGBA')
    alpha = np.where(r <= 1, 255, np.exp(-((r-1)/.15)**2)*78)
    out.putalpha(Image.fromarray(alpha.astype('uint8')))
    return out.resize((44,44), Image.Resampling.LANCZOS)


def glyph(name, ink):
    s = 5
    pic = Image.new('RGBA', (32*s, 32*s))
    g = ImageDraw.Draw(pic)

    def line(*points, stroke=1.6):
        g.line([round(v*s) for v in points], fill=ink, width=round(stroke*s), joint='curve')
        for a,b in (points[:2],points[-2:]):
            d = stroke/2
            g.ellipse(((a-d)*s,(b-d)*s,(a+d)*s,(b+d)*s),fill=ink)

    def box(x1,y1,x2,y2):
        return tuple(t*s for t in (x1,y1,x2,y2))

    if name == 'mic':
        g.rounded_rectangle(box(12.5,6.5,19.5,18.5),radius=s*3.5,outline=ink,width=8)
        g.arc(box(9,7.5,23,22),0,180,fill=ink,width=8)
        line(16,22,16,25.5)
    elif name in ('sound','mute'):
        line(8,13,11,13,16,9,16,23,11,19,8,19,8,13)
        if name=='sound':
            for r in (5,8):
                g.arc(box(16-r,16-r,16+r,16+r),-48,48,fill=ink,width=8)
        else:
            line(20,14,24,18)
            line(20,18,24,14)
    elif name == 'up':
        line(9,10,23,10)
        line(11,21,16,16,21,21)
    elif name == 'down':
        return glyph('up',ink).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    elif name=='close':
        line(11,11,21,21)
        line(21,11,11,21)
    elif name=='min':
        line(10,16,22,16)
    elif name=='expand':
        line(10,15,10,10,15,10)
        line(17,22,22,22,22,17)
    elif name=='stop':
        g.rounded_rectangle(box(10,10,22,22),radius=3*s, fill=ink)
    elif name=='shield':
        line(16,8,23,11,22,19,20,22,16,24,12,22,10,19,9,11,16,8)
        line(13,16,15,18,19,14)
    elif name=='grip':
        for x in (11,16,21):
            for y in (14,19):
                g.ellipse(box(x-1,y-1,x+1,y+1),fill=ink)
    return pic.resize((32,32),Image.Resampling.LANCZOS)


def cap(w,h,ink,bottom):
    r = h/2
    y,x = np.mgrid[:h,:w]+.5
    d = r-np.hypot(np.maximum(abs(x-w/2)-w/2+r,0),y-r)
    a = (y/h)[...,None]
    rgb = color(ink)*(1-a)+color(bottom)*a
    rgb += np.clip(1.5-d,0,1)[...,None]*24
    out = image(rgb).convert('RGBA')
    out.putalpha(Image.fromarray((np.clip(d+.5,0,1)*255).astype('uint8')))
    return out


def build():
    atlas = Image.new('RGBA',(W,340))
    atlas.paste(plate(W,H,26),(0,0))
    atlas.paste(plate(174,52,26,True),(0,H))
    atlas.paste(orb(),(180,H))
    for i,name in enumerate(('mic','mute','sound','up','down','min','close','expand','stop','shield','grip')):
        for j,ink in enumerate((GLYPH, MINT)):
            if name=='stop': ink='#ffb5c2' if not j else '#ffffff'
            if name=='grip': ink='#8997b3'
            atlas.paste(glyph(name,ink),(i*32,224+j*32))
    for i,(w,h,top,bottom) in enumerate(((74,36,'#b1ffee','#64e3cf'),(74,36,'#dcfff5','#9dffe2'),
            (74,36,'#474f64','#383e54'),(64,36,'#813f58','#633449'),(66,26,'#31776d','#235552'),
            (66,26,'#363d51','#2d3549'),(32,32,'#91415b','#612a42'))):
        atlas.paste(cap(w,h,top,bottom),(i*80,292))
    atlas.save(Path(__file__).with_name('nexus_ghost_glass.png'), optimize=True)


if __name__ == '__main__':
    build()
