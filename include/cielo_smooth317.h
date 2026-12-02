#pragma once
#include <stdint.h>
#include "cielo_engine.h"
namespace cielo96 { namespace smooth317 {
constexpr uint32_t MinGapMs=7500, FastMs=10000, NormalMs=15000, SafeMs=30000, HealthyMs=120000, EvalMs=1000;
// Preserve original minute-level OFF/ON obligations. The profile points remain untouched.
inline cielo::PvValue pv(const cielo::PvPoint* p,size_t n,uint32_t s){
 if(s>86400UL)return {0,0,0,0};
 auto v=cielo::atSecond(p,n,s);auto m=cielo::at(p,n,s/60);
 if(!m.brightness)return m;
 if(!v.brightness)v.brightness=1;
 return v;
}
inline cielo::ChiValue ch(const cielo::ChiPoint* p,size_t n,uint32_t s){
 if(s>86400UL)return {0,0,0};
 auto v=cielo::atSecond(p,n,s);auto m=cielo::at(p,n,s/60);
 // V5 low-light steps: hold the stored RGB until the next point's minute.
 // 10 is the boundary; all higher/coloured transitions retain 3.17 behaviour.
 if(cielo::valid(p,n)){
  const auto step=[](const cielo::ChiPoint& x){return (x.r==x.g&&x.g==x.b&&x.r<=10)||(x.r==1&&x.g==1&&x.b==2);};
  for(size_t i=0;i+1<n;++i){const auto& a=p[i];const auto& b=p[i+1];
   if(s>=uint32_t(a.minute)*60UL&&s<uint32_t(b.minute)*60UL){
    if(step(a)&&step(b))return {a.r,a.g,a.b};
    break;
   }
  }
 }
 if(!(m.r||m.g||m.b)||!(v.r||v.g||v.b))return m;
 return v;
}
inline unsigned diff(unsigned a,unsigned b){return a>b?a-b:b-a;}
inline unsigned delta(cielo::PvValue a,cielo::PvValue b){return diff(a.r,b.r)+diff(a.g,b.g)+diff(a.b,b.b)+4*diff(a.brightness,b.brightness);}
inline unsigned delta(cielo::ChiValue a,cielo::ChiValue b){return diff(a.r,b.r)+diff(a.g,b.g)+diff(a.b,b.b);}
inline uint32_t interval(unsigned change,bool safe,bool both=false){return !safe?SafeMs:change>=4&&!both?FastMs:NormalMs;}
struct Gate {
 bool sampled=false,healthy=false,accelerated=false;uint32_t last=0,healthySince=0,errors=0,soft=0,fallbacks=0;
 bool tick(uint32_t now,bool safe,uint32_t e,uint32_t t){
  if(sampled&&uint32_t(now-last)<EvalMs)return accelerated;
  const bool incident=sampled&&(errors!=e||soft!=t||uint32_t(now-last)>5000UL);sampled=true;last=now;errors=e;soft=t;
  if(!safe||incident){if(accelerated)++fallbacks;healthy=false;accelerated=false;return false;}
  if(!healthy){healthy=true;healthySince=now;}
  accelerated=uint32_t(now-healthySince)>=HealthyMs;return accelerated;
 }
};
struct Planner {
 uint32_t lastHold=0;bool heldOnce=false;
 uint32_t last[2]{},completed=0,held=0,changes[2]{},minGap=0,maxGap=0;
 uint8_t previous=0;bool seen=false,polled[2]{};
 struct Sample {uint32_t epoch=0,uptime=0,latency=0;uint8_t device=0,old[4]{},next[4]{};bool prior=false;};
 Sample history[24]{};uint8_t head=0,count=0;
 void trace(uint32_t epoch,uint32_t now,uint32_t ms,uint8_t d,bool known,const uint8_t* a,const uint8_t* b){
  auto& v=history[head];v.epoch=epoch;v.uptime=now;v.latency=ms;v.device=d;v.prior=known;
  for(uint8_t i=0;i<4;i++){v.old[i]=a[i];v.next[i]=b[i];}
  head=(head+1)%24;if(count<24)++count;
 }
 bool due(uint8_t d,uint32_t now,uint32_t period)const{return !polled[d]||uint32_t(now-last[d])>=period;}
 void poll(uint8_t d,uint32_t now){polled[d]=true;last[d]=now;}
 bool permit(uint8_t d,uint32_t now)const{return !seen||d==previous||uint32_t(now-completed)>=MinGapMs;}
 void hold(uint32_t now){if(!heldOnce||uint32_t(now-lastHold)>=EvalMs){heldOnce=true;lastHold=now;++held;}}
 // If the other lamp has a changed target waiting, do not restart the gap by
 // serving the previously changed lamp again. Heartbeats never reset the gap.
 int choose(uint32_t now,bool a,bool b,bool ac,bool bc){
  if(!a&&!b)return -1;
  if(a&&b&&ac&&bc){const uint8_t d=seen?uint8_t(1-previous):0;if(permit(d,now))return d;hold(now);return -1;}
  if(a&&ac){if(permit(0,now))return 0;hold(now);return b&&!bc?1:-1;}
  if(b&&bc){if(permit(1,now))return 1;hold(now);return a&&!ac?0:-1;}
  if(a&&b)return seen?1-previous:0;
  return a?0:1;
 }
 void ack(uint8_t d,uint32_t now){if(seen&&d!=previous){uint32_t gap=now-completed;if(!minGap||gap<minGap)minGap=gap;if(gap>maxGap)maxGap=gap;}seen=true;previous=d;completed=now;++changes[d];}
};
// Historical 9.3 red-flash mitigation. Always write ALL channels (including
// heartbeat/zero), no cache-based suppression. Unknown state uses original order.
inline uint8_t channelAt(bool known,uint8_t oldRed,uint8_t newRed,uint8_t slot){
 return known&&newRed>oldRed?uint8_t((slot+1)%3):slot;
}
}}
