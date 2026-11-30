"""Compile actual candidate engine and plan a full day with the exact V5 gen22.
Model: one-second scheduling, 94/285 ms nominal completion, no hardware.
"""
from pathlib import Path
import json,subprocess,tempfile
j=json.loads(Path('reference/V5_GEN22_RECOVERY317.json').read_text())
pv=j['lights']['pezverde']['points'];ch=j['lights']['chihiros']['points']
assert len(pv)==37 and len(ch)==46
p='cielo::PvPoint pvpts[]={'+','.join('{'+','.join(map(str,x))+'}' for x in pv)+'};\n'
c='cielo::ChiPoint chpts[]={'+','.join('{'+','.join(map(str,x))+'}' for x in ch)+'};\n'
body=r'''
#include "cielo_smooth317.h"
#include <cassert>
#include <cstdio>
using namespace cielo96::smooth317;
'''+p+c+r'''
int main(){
 unsigned peakP=0,peakC=0,peakB=0;Planner plan; cielo::PvValue pprev{};cielo::ChiValue cprev{};bool pvknown=false,chknown=false;
 unsigned count[2]{},same[2]{};uint32_t last[2]{};bool wasOff=true;
 for(uint32_t sec=0;sec<86400;sec++){
  const auto p=pv(pvpts,37,sec);const auto c=ch(chpts,46,sec);
  const auto pm=cielo::at(pvpts,37,sec/60);const auto cm=cielo::at(chpts,46,sec/60);
  assert((p.brightness==0)==(pm.brightness==0));assert((!(c.r||c.g||c.b))==(!(cm.r||cm.g||cm.b)));
  if(sec%60==0){assert(delta(p,pm)==0);assert(delta(c,cm)==0);}
  if(sec>=1378*60&&sec<1379*60)assert(c.r==2&&c.g==2&&c.b==2);
  const uint32_t now=sec*1000, future=sec<86370?sec+30:86399;
  if(!p.brightness){if(!wasOff)plan.ack(0,now+94);wasOff=true;pvknown=false;}
  const bool pc=p.brightness&&(!pvknown||delta(p,pprev)),cc=!chknown||delta(c,cprev);
  const bool pt=p.brightness&&(pc||delta(p,pv(pvpts,37,future))),ct=cc||delta(c,ch(chpts,46,future));
  bool a=p.brightness&&(!pvknown||(pc&&plan.due(0,now,interval(delta(p,pprev),true,pt&&ct)))||now-last[0]>=60000);
  bool b=!chknown||(cc&&(!(c.r||c.g||c.b)||plan.due(1,now,interval(delta(c,cprev),true,pt&&ct))))||now-last[1]>=60000;
  int d=b&&cc&&!(c.r||c.g||c.b)?1:a&&wasOff?0:plan.choose(now,a,b,pc,cc);
  if(d<0)continue;plan.poll(d,now);last[d]=now;
  if(d==0){if(pc){if(pvknown){unsigned jump=diff(p.r,pprev.r);if(diff(p.g,pprev.g)>jump)jump=diff(p.g,pprev.g);if(diff(p.b,pprev.b)>jump)jump=diff(p.b,pprev.b);if(jump>peakP)peakP=jump;if(diff(p.brightness,pprev.brightness)>peakB)peakB=diff(p.brightness,pprev.brightness);}count[0]++;plan.ack(0,now+94);}else same[0]++;pprev=p;pvknown=true;wasOff=false;}
  else{if(cc){if(chknown){unsigned jump=diff(c.r,cprev.r);if(diff(c.g,cprev.g)>jump)jump=diff(c.g,cprev.g);if(diff(c.b,cprev.b)>jump)jump=diff(c.b,cprev.b);if(jump>peakC)peakC=jump;}count[1]++;plan.ack(1,now+285);}else same[1]++;cprev=c;chknown=true;}
 }
 assert(count[0]>450&&count[1]>200);assert(peakP<=6&&peakC<=3&&peakB<=2);
 printf("V5 simulated changes PV=%u CH=%u heartbeat PV=%u CH=%u maxRGB PV=%u CH=%u maxBrightness=%u minGapIncludingSafety=%u\n",count[0],count[1],same[0],same[1],peakP,peakC,peakB,plan.minGap);
}
'''
# Avoid misleading indentation warning, keep -Werror for actual engine.
body=body.replace('if(d<0)continue;plan.poll','if(d<0)continue;\n  plan.poll')
with tempfile.TemporaryDirectory() as d:
 f=Path(d)/'v5.cpp';f.write_text(body);e=Path(d)/'v5';subprocess.run(['g++','-std=c++11','-Wall','-Wextra','-Werror','-fsanitize=undefined','-Iinclude',str(f),'-o',str(e)],check=True);subprocess.run([str(e)],check=True)
