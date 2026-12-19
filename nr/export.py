# SPDX-License-Identifier: GPL-3.0-or-later
# export.py GTCRN: gtcrn_weights.h from the trained network, see README.md
import sys,torch,numpy as np
sys.path.insert(0,sys.argv[1]+'/stream')
from gtcrn import GTCRN; from gtcrn_stream import StreamGTCRN; from modules.convert import convert_to_stream
m=GTCRN().eval(); m.load_state_dict(torch.load(sys.argv[1]+'/stream/onnx_models/model_trained_on_dns3.tar',map_location='cpu',weights_only=False)['model']); s=StreamGTCRN().eval(); convert_to_stream(s,m)
d={k:v.double().numpy() for k,v in s.state_dict().items()}; O=[]
def arr(n,x): x=np.asarray(x).ravel(); O.append('static const float %s[%d] = {\n%s\n};\n'%(n,len(x),',\n'.join(', '.join('%.9gf'%v if ('.' in '%.9g'%v or 'e' in '%.9g'%v) else '%.9g.0f'%v for v in x[i:i+8]) for i in range(0,len(x),8))))
def conv(c,b,tr=False): # weights [out][in/g] or, transposed, [in][out/g]; the batch norm goes into them
    w,bi=d[c+'.weight'],d[c+'.bias']; g=d[b+'.weight']/np.sqrt(d[b+'.running_var']+1e-5); off=d[b+'.bias']-d[b+'.running_mean']*g
    if tr:
        n=w.shape[1]; gr=len(g)//n; w=w.copy(); gi=w.shape[0]//gr
        for i in range(w.shape[0]):
            for o in range(n): w[i,o]*=g[(i//gi)*n+o]
    else: w=w*g[:,None,None,None]
    return w,bi*g+off
def gru(p,suf,n):
    wi,wh,bi,bh=[d[p+'.'+k+'_l0'+suf] for k in('weight_ih','weight_hh','bias_ih','bias_hh')]; H=wh.shape[1]; b=bi.copy(); b[:2*H]+=bh[:2*H]
    arr(n+'_i',wi.T); arr(n+'_h',wh.T); arr(n+'_b',b); arr(n+'_n',bh[2*H:])
erb=d['erb.erb_fc.weight']; ier=d['erb.ierb_fc.weight'].T; R=[(int(np.flatnonzero((erb[k]!=0)|(ier[k]!=0)).min()),int(np.flatnonzero((erb[k]!=0)|(ier[k]!=0)).max())+1) for k in range(64)]
arr('w_erb',erb); arr('w_ierb',ier); O.append('static const int erb_range[64][2] = { %s };\n'%', '.join('{ %d, %d }'%r for r in R))
for n,p,tr in(('e0','encoder.en_convs.0',0),('e1','encoder.en_convs.1',0),('d3','decoder.de_convs.3',1),('d4','decoder.de_convs.4',1)):
    w,b=conv(p+'.conv',p+'.bn',tr); arr('w_'+n,w); arr('b_'+n,b)
    if n!='d4': O.append('static const float p_%s = %.9gf;\n'%(n,d[p+'.act.weight'][0]))
T={}
for side,p0,dl in(('enc','encoder.en_convs.%d',(1,2,5)),('dec','decoder.de_convs.%d',(5,2,1))):
    L=[]
    for i in range(3):
        p=p0%(i+2 if side=='enc' else i); n='%s%d'%(side,i); tr=side=='dec'
        w,b=conv(p+'.point_conv1',p+'.point_bn1',tr); w=w[...,0,0]; w=w.T if tr else w; arr(n+'_w1',w); arr(n+'_b1',b)   # [16][24], 24 = channel * 3 + k
        dc=p+('.depth_conv.ConvTranspose2d' if tr else '.depth_conv.Conv2d'); w,b=conv(dc,p+'.depth_bn'); arr(n+'_w2',w); arr(n+'_b2',b)
        w,b=conv(p+'.point_conv2',p+'.point_bn2',tr); w=w[...,0,0]; w=w.T if tr else w; arr(n+'_w3',w); arr(n+'_b3',b)
        gru(p+'.tra.att_gru','',n+'_g'); arr(n+'_fw',d[p+'.tra.att_fc.weight']); arr(n+'_fb',d[p+'.tra.att_fc.bias'])
        L.append('    { %s, %.9gf, %.9gf, %d },\n'%(', '.join(n+q for q in('_w1','_b1','_w2','_b2','_w3','_b3','_g_i','_g_h','_g_b','_g_n','_fw','_fb')),d[p+'.point_act.weight'][0],d[p+'.depth_act.weight'][0],dl[i]))
    T[side]=L
D=[]
for k in(0,1):
    p='dpgrnn%d.'%(k+1); n='dp%d'%k
    for q in(1,2):
        gru(p+'intra_rnn.rnn%d'%q,'','%s_r%du'%(n,q)); gru(p+'intra_rnn.rnn%d'%q,'_reverse','%s_r%dd'%(n,q)); gru(p+'inter_rnn.rnn%d'%q,'','%s_t%d'%(n,q))
    for a in('intra','inter'):
        arr('%s_%s_fw'%(n,a),d[p+a+'_fc.weight']); arr('%s_%s_fb'%(n,a),d[p+a+'_fc.bias']); arr('%s_%s_lw'%(n,a),d[p+a+'_ln.weight']); arr('%s_%s_lb'%(n,a),d[p+a+'_ln.bias'])
    r=['%s_r%s'%(n,x) for x in('1u','1d','2u','2d')]; t=['%s_t1'%n,'%s_t2'%n]
    D.append('    { '+', '.join('{ '+', '.join(x+e for x in r)+' }' for e in('_i','_h','_b','_n'))+',\n      '+', '.join('{ '+', '.join(x+e for x in t)+' }' for e in('_i','_h','_b','_n'))+',\n      '+', '.join('%s_%s%s'%(n,a,e) for a in('intra','inter') for e in('_fw','_fb','_lw','_lb'))+' },\n')
open('gtcrn_weights.h','w').write('/* GTCRN, trained on DNS3. Copyright (c) 2024 Rong Xiaobin, MIT license,\n * https://github.com/Xiaobin-Rong/gtcrn. Made by export.py, do not edit. */\n\n'+''.join(O)+'\n/* the tables of the layers, for gtcrn.c */\n#define GTCRN_ENC \\\n'+''.join(x.rstrip('\n')+' \\\n' for x in T['enc'])+'\n#define GTCRN_DEC \\\n'+''.join(x.rstrip('\n')+' \\\n' for x in T['dec'])+'\n#define GTCRN_DP \\\n'+''.join(y+' \\\n' for x in D for y in x.rstrip('\n').split('\n'))+'\n')
