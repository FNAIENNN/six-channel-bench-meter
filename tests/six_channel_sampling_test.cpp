#include "../firmware/bench_meter/meter_sampling.h"
#include <cassert>
#include <iostream>
int main() {
  const uint8_t expected[8][2]={{6,0},{6,64},{6,128},{6,192},{7,0},{7,64},{7,128},{7,192}};
  for(uint8_t ch=0;ch<8;++ch){auto c=mcp3208Command(ch);assert(c.bytes[0]==expected[ch][0]);assert(c.bytes[1]==expected[ch][1]);assert(c.bytes[2]==0);}
  SampleWindow windows[6];
  for(int i=0;i<400;++i){windows[0].add(2048);windows[1].add(4095);windows[2].add(1900+(i%4==1||i%4==3?100:i%4==2?200:0));windows[3].add(1400+(i%4==1||i%4==3?100:i%4==2?200:0));windows[4].add(1200+(i%4==1||i%4==3?200:i%4==2?400:0));windows[5].add(1800);}
  assert(windows[0].mean()==2048&&windows[0].rms()==0);
  assert(windows[1].mean()==4095&&windows[1].rms()==0&&windows[1].squares>UINT32_MAX);
  assert(windows[2].mean()==2000&&windows[2].minimum==1900&&windows[2].maximum==2100);
  assert(std::abs(windows[2].rms()-std::sqrt(5000))<1e-9);
  assert(windows[2].rms()==windows[3].rms());
  assert(windows[3].mean()==1500&&windows[0].count==400);
  assert(windows[4].count==400&&windows[5].count==400);
  assert(windows[4].mean()==1400&&std::abs(windows[4].rms()-std::sqrt(20000))<1e-9);
  assert(windows[5].mean()==1800&&windows[5].rms()==0);
  std::cout<<"PASS: all MCP3208 address bits, six independent channel statistics, DC removal, 64-bit full-scale accumulation\n";
}
