import numpy as np, math
from PIL import Image, ImageDraw, ImageFont
from scipy.ndimage import distance_transform_edt as edt
EM=44; SS=4; SPREAD=6
font=ImageFont.truetype('/usr/share/fonts/opentype/inter/Inter-SemiBold.otf', EM*SS)
data=bytearray(); gl=[]
for code in range(32,127):
    ch=chr(code)
    adv=font.getlength(ch)/SS
    bb=font.getbbox(ch,anchor='ls')
    l,t,r,b=bb
    if code==32 or r<=l:
        gl.append((len(data),0,0,0,0,adv)); continue
    x0=math.floor(l/SS)-SPREAD; y0=math.floor(t/SS)-SPREAD
    x1=math.ceil(r/SS)+SPREAD; y1=math.ceil(b/SS)+SPREAD
    w=x1-x0; h=y1-y0
    im=Image.new('L',(w*SS,h*SS),0)
    ImageDraw.Draw(im).text((-x0*SS,-y0*SS),ch,font=font,fill=255,anchor='ls')
    a=np.array(im)>127
    din=edt(a); dout=edt(~a)
    sd=(din-dout)/SS  # +inside, atlas px
    sd=sd[SS//2::SS, SS//2::SS][:h,:w]
    v=np.clip(128+sd*(127.0/SPREAD),0,255).astype(np.uint8)
    off=len(data); data+=v.tobytes()
    gl.append((off,w,h,x0,y0,adv))
with open('/home/claude/patchhub-ps4/app/src/font_sdf.h','w') as f:
    f.write('// Fuente suave (Inter SemiBold, licencia OFL) como campo de distancia (SDF). Generado por tools/gen_font.py\n#pragma once\n')
    f.write('#define SDF_EM %d\n#define SDF_SPREAD %d\n'%(EM,SPREAD))
    f.write('struct SdfG { unsigned int off; unsigned char w, h; short bx, by; unsigned short adv8; };\n')
    f.write('static const SdfG SDFG[95] = {\n')
    for (o,w,h,bx,by,adv) in gl: f.write('{%d,%d,%d,%d,%d,%d},\n'%(o,w,h,bx,by,round(adv*8)))
    f.write('};\nstatic const unsigned char SDFD[%d] = {\n'%len(data))
    for i in range(0,len(data),32): f.write(','.join(str(x) for x in data[i:i+32])+',\n')
    f.write('};\n')
print(len(data))
