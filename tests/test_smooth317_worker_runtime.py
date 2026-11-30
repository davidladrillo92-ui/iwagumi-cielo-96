"""Compile and exercise actual sendCh() extracted from the candidate worker."""
from pathlib import Path
import subprocess,tempfile
s=Path('src/cielo_ble_worker.cpp').read_text();a=s.index('bool sendCh(');b=s.index('\n}',a)+2;fn=s[a:b]
mock=r'''
#include <cassert>
#include <cstdint>
#include <vector>
#include "cielo_smooth317.h"
#include "cielo_ble_queue.h"
#include "cielo_codec.h"
namespace cielo96 {
struct Target {bool manualEntered=true,chLevelsKnown317=false;uint8_t chRed317=0;} targets[2];
uint16_t chMessageId=1;bool connectOK=true;int failAt=-1;unsigned calls=0;std::vector<uint8_t> channels,values;
bool connect(Target&,const char*&){return connectOK;}
bool put(Target&,const uint8_t* f,size_t n,const char*&){++calls;if(failAt==int(calls))return false;if(n==9){channels.push_back(f[6]);values.push_back(f[7]);}return true;}
'''
main=r'''
}
int main(){using namespace cielo96;using namespace cielo::ble;const char* err="OK";Command c{};c.action=Action::Apply;c.r=10;c.g=20;c.b=30;
 assert(sendCh(c,err));assert((channels==std::vector<uint8_t>{0,1,2}));assert((values==std::vector<uint8_t>{10,20,30}));assert(targets[1].chLevelsKnown317);
 channels.clear();values.clear();c.r=11;assert(sendCh(c,err));assert((channels==std::vector<uint8_t>{1,2,0}));assert((values==std::vector<uint8_t>{20,30,11}));
 channels.clear();c.r=9;assert(sendCh(c,err));assert((channels==std::vector<uint8_t>{0,1,2}));
 channels.clear();c.r=12;failAt=calls+2;assert(!sendCh(c,err));assert(!targets[1].chLevelsKnown317);failAt=-1;channels.clear();assert(sendCh(c,err));assert((channels==std::vector<uint8_t>{0,1,2}));
 channels.clear();c.r=c.g=c.b=0;assert(sendCh(c,err));assert((channels==std::vector<uint8_t>{0,1,2}));
 unsigned before=calls;c.action=Action::RestoreAuto;assert(!sendCh(c,err)&&calls==before);
}
'''
with tempfile.TemporaryDirectory() as d:
 p=Path(d)/'worker.cpp';p.write_text(mock+fn+main);e=Path(d)/'worker';subprocess.run(['g++','-std=c++11','-Wall','-Wextra','-Werror','-Iinclude',str(p),'-o',str(e)],check=True);subprocess.run([str(e)],check=True)
print('PASS actual sendCh: all 3 frames, historical RGB order, partial failure invalidation, zero, blocked RestoreAuto')
