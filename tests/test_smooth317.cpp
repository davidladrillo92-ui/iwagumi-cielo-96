#include "cielo_smooth317.h"
#include <cassert>
using namespace cielo96::smooth317;
int main(){
 cielo::PvPoint p[]={{0,0,0,0,0},{1,100,20,10,1},{2,200,40,20,2},{3,0,0,0,0}};
 assert(pv(p,4,30).brightness==0);assert(pv(p,4,75).r==125);assert(pv(p,4,179).brightness==1);assert(pv(p,4,180).brightness==0);assert(pv(p,4,90000).brightness==0);
 cielo::ChiPoint c[]={{0,0,0,0},{1379,2,2,2},{1380,1,1,2},{1440,0,0,0}};
 assert(ch(c,4,1379*60+59).r==2);assert(ch(c,4,1380*60).r==1);
 cielo::ChiPoint v5[]={{1377,3,3,3},{1378,2,2,2},{1379,1,1,2},{1380,1,1,2}};
 for(unsigned i=0;i<60;++i){auto v=ch(v5,4,1378*60+i);assert(v.r==2&&v.g==2&&v.b==2);}assert(ch(v5,4,1379*60).r==1);
 Planner x;assert(x.due(0,0,10000));x.poll(0,0);assert(!x.due(0,9999,10000));assert(x.due(0,10000,10000));x.ack(0,100);assert(!x.permit(1,7599));assert(x.permit(1,7600));x.ack(1,7600);assert(x.minGap==7500);
 assert(interval(4,true)==10000);assert(interval(4,false)==30000);assert(interval(4,true,true)==15000);
 x.hold(100);x.hold(101);assert(x.held==1);x.hold(1100);assert(x.held==2);Planner wrap;wrap.ack(0,0xfffffff0u);assert(!wrap.permit(1,10));assert(wrap.permit(1,7500));
 // Both continuously changing: choose strictly alternating; no repeat of the
 // previous lamp while another changed target waits out the visual gap.
 Planner f;for(uint32_t now=0;now<600000;now+=1000){int d=f.choose(now,f.due(0,now,15000),f.due(1,now,15000),true,true);if(d>=0){f.poll(d,now);f.ack(d,now+300);}}
 assert(f.changes[0]>=35&&f.changes[1]>=35);assert(diff(f.changes[0],f.changes[1])<=1);assert(f.minGap>=7500);
 Planner y;y.ack(0,10);assert(y.choose(5000,true,true,true,true)==-1);assert(y.choose(8000,true,true,true,true)==1);assert(y.choose(5000,true,true,false,true)==0); // unchanged heartbeat may proceed
 Gate g;for(uint32_t t=0;t<=120000;t+=1000)assert(g.tick(t,true,0,0)==(t==120000));assert(!g.tick(121000,true,0,1));assert(g.fallbacks==1);for(uint32_t t=122000;t<=242000;t+=1000)assert(g.tick(t,true,0,1)==(t==242000));assert(!g.tick(300000,true,0,1));assert(g.fallbacks==2);
 Gate z;const uint32_t start=0xffff0000U;for(uint32_t t=0;t<=120000;t+=1000)assert(z.tick(start+t,true,0,0)==(t==120000));assert(!z.tick(start+121000,false,0,0));
 for(unsigned known=0;known<2;known++)for(unsigned a=0;a<=100;a++)for(unsigned b=0;b<=100;b++){unsigned mask=0;for(uint8_t slot=0;slot<3;slot++){uint8_t channel=channelAt(known,a,b,slot);assert(channel<3);mask|=1U<<channel;}assert(mask==7);assert(channelAt(known,a,b,0)==(known&&b>a?1:0));}
 uint8_t a[]={1,2,3,4},b[]={5,6,7,8};for(unsigned i=0;i<30;i++)f.trace(i,i*1000,90,0,true,a,b);assert(f.count==24&&f.history[(f.head+24-f.count)%24].epoch==6);
}
