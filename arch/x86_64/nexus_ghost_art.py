"""Regenerate the small Ghost Live sprite sheet. Only the artist needs numpy and Pillow."""
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

W, H = 500, 66
CARD = '#303942'
MINT, GLYPH = '#90e8ff', '#e4e6f1'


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
    # Dark smoked glass. Keep the field and icon beds seamless with the shell.
    rgb += np.exp(-((x-28)**2/960 + (y-h*.4)**2/720))[...,None]*[5,19,32]
    rgb += np.exp(-((x-w+22)**2/880 + (y-h)**2/420))[...,None]*[20,10,30]
    rgb += (np.exp(-np.maximum(d,0)/3.6)*(.42 + (1-v)**3))[...,None]*[19,22,32]
    shine = .17 + .30*(1-v)**4 + .1*np.cos(8*u+v*2)**8
    rim = (np.clip(1.25-np.abs(d-.38),0,1)*shine)[...,None]
    rgb = rgb*(1-rim)+rim*([174,220,249]+u[...,None]*[60,-36,0])
    rgb[d < 0] = (1,2,3)  # Tk's exact corner key, even without native shape clipping.
    return image(rgb)


def capsule(active):
    """Gloss and inner rim for the small, rounded voice and idle states."""
    w, h = 294, 44
    y, x = np.mgrid[:h, :w] + .5
    u, v = x / w, y / h
    r = h / 2
    d = r - np.hypot(np.maximum(np.abs(x-w/2)-w/2+r, 0), y-r)
    stops = (['365675', '304f71', '354d71', '484e7a'] if active else
             ['344650', '384950', '3c4249', '46484f'])
    rgb = np.stack([np.interp(v, [0,.27,.74,1], channel)
                    for channel in np.array([color('#' + c) for c in stops]).T], axis=-1)
    highlight = np.exp(-((u-.85)**2/.025 + (v-.95)**2/.45))
    if active:
        rgb += highlight[...,None] * [34, 19, 47]
    rgb += np.exp(-np.maximum(0,d[...,None])/3.2) * [17,19,22]
    rim = (.13 + .45*(1-v)**4 + .10*np.cos(u*7+v*2)**4)
    rgb += (np.clip(1.1-np.abs(d-.28), 0, 1)*rim)[...,None] * [196,207,219]
    rgb[d < 0] = (1,2,3)
    return image(rgb)


def small_control(active):
    s = 8
    im = Image.new('RGBA', (s*34,s*34))
    draw = ImageDraw.Draw(im)
    def box(*pts):
        return tuple(round(s*p) for p in pts)

    if active:
        draw.ellipse(box(2.5, 2.5, 31.5, 31.5), fill='white')
        draw.rounded_rectangle(box(11.5, 11.5, 22.5, 22.5), radius=2*s, fill='#445d80')
    else:
        stroke = round(1.65*s)
        draw.rounded_rectangle(box(13.75, 8.2, 20.25, 19.4), radius=3.25*s,
                               outline='white', width=stroke)
        draw.arc(box(10.35, 9.45, 23.65, 22.7), 0, 180, fill='white', width=stroke)
        draw.line(box(17, 22, 17, 25), fill='white', width=stroke)
        for x,y in ((11.1, 16), (22.9, 16), (17,25)):
            draw.ellipse(box(x-.8,y-.8,x+.8,y+.8), fill='white')
    return im.resize((34,34),Image.Resampling.LANCZOS)


def orb():
    """Folded glass waves, lit along their upper edge."""
    s = 6
    y, x = (np.mgrid[:44*s, :44*s] + .5 - 22*s) / (s*17.75)
    r = np.hypot(x,y)
    z = np.sqrt(np.maximum(0,1-r*r))
    rgb = np.zeros((*r.shape,3)) + [20, 19, 66]
    rgb += ((.4-.27*x-.25*y)*z)[...,None]*[65,109,172]
    for i,(a,b,amp,phase,col) in enumerate(((.7,.07,.28,.85,[50,136,205]),
            (-.38,.28,.36,-.45,[102,44,232]),(-.12,.42,.22,.1,[6,106,198]))):
        t = (y*np.cos(a)+x*np.sin(a)-b+amp*np.sin(3*x+phase)+.23*z)
        weight = np.exp(-(t/.32)**2)*z
        rgb += weight[...,None]*col
        rgb += (np.exp(-(t/.039)**2)*z)[...,None]*[96,101,118]
        rgb *= (1-.44*np.exp(-((t-.31)/.19)**2)*z)[...,None]
    rgb += (np.exp(-((r-.956)/.037)**2)*(.53-.14*x-.20*y))[...,None]*[124,185,218]
    rgb += np.exp(-((x+.34)**2+(y+.66)**2)/.07)[...,None]*[163,164,150]
    rgb += np.exp(-((x-.38)**2+(y-.68)**2)/.034)[...,None]*[135,60,126]
    out = image(rgb).convert('RGBA')
    alpha = np.where(r<=1,255,np.exp(-((r-1)/.13)**2)*66)
    out.putalpha(Image.fromarray(alpha.astype('uint8')))
    return out.resize((44,44),Image.Resampling.LANCZOS)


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
    elif name=='more':
        for x in (9,16,23):
            g.ellipse(box(x-1.5,14.5,x+1.5,17.5), fill=ink)
    elif name=='send':
        line(16,23,16,9,stroke=2)
        line(9.5,15.5,16,9,22.5,15.5,stroke=2)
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
    atlas = Image.new('RGBA',(W,432))
    for active in (False, True):
        y = 342 + active*44
        base = capsule(active)
        atlas.paste(base, (0,y))
        control = base.crop((254,5,288,39)).convert('RGBA')
        control.alpha_composite(small_control(active))
        atlas.paste(control, (300,y))
    atlas.paste(plate(W,H,33),(0,0))
    atlas.paste(plate(174,52,26,True),(0,H))
    atlas.paste(orb(),(180,H))
    for i,name in enumerate(('mic','mute','sound','up','down','min','close','expand','stop','shield','more','send')):
        for j,ink in enumerate((GLYPH, MINT)):
            if name=='stop': ink='#ffffff'
            if name=='send': ink='#0d101c'
            atlas.paste(glyph(name,ink),(i*32,224+j*32))
    for i,(w,h,top,bottom) in enumerate(((42,42,'#ffffff','#e3e7f9'),(42,42,'#e4fdff','#a4edff'),
            (42,42,'#565e78','#384056'),(42,42,'#ff707e','#e53358'),(66,26,'#3c476a','#283353'),
            (66,26,'#292d3b','#1b1e2b'),(32,32,'#ff707e','#e53358'))):
        atlas.paste(cap(w,h,top,bottom),(i*68,292))
    atlas.save(Path(__file__).with_name('nexus_ghost_glass.png'), optimize=True)


if __name__ == '__main__':
    build()
