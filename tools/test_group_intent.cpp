// Standalone test of the player group post parser.
// Build and run: g++ -std=c++17 -Wall -Wextra -Isrc tools/test_group_intent.cpp -o /tmp/gi && /tmp/gi
#include "AzerothVoicesGroupIntent.h"
#include <cstdio>
#include <cstdlib>
using namespace AzerothVoices;
static int checks=0;
#define CHECK(c) do{++checks; if(!(c)){std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#c);std::exit(1);}}while(0)
int main(){
  std::vector<GroupPostDungeon> d = { {{"sm lib","lib","library"},5}, {{"sm","scarlet monastery"},5}, {{"rfc","ragefire"},5},
    {{"mc","molten core"},40}, {{"frostmane","frostmane hollow"},5}, {{"wc","wailing caverns"},5} };
  GroupPost p = ParseGroupPost("LFM sm lib need heals", d);
  CHECK(p.kind==1 && p.dungeon==0 && p.label=="sm lib" && p.needHealers==1 && p.missing==1);
  p = ParseGroupPost("lf2m rfc tank and dps", d);
  CHECK(p.kind==1 && p.dungeon==2 && p.missing==2 && p.needTanks==1 && p.needDamage==1);
  p = ParseGroupPost("LF30M MC", d);
  CHECK(p.kind==1 && p.dungeon==3 && p.missing==30 && p.size==40);
  p = ParseGroupPost("lfm mc 32/40 need heals", d);
  CHECK(p.kind==1 && p.missing==8);
  p = ParseGroupPost("lfg wc 18 warrior tank", d);
  CHECK(p.kind==2 && p.dungeon==5 && p.role==1);
  p = ParseGroupPost("lfg frostmane", d);
  CHECK(p.kind==2 && p.dungeon==4);
  p = ParseGroupPost("LF healer for SM", d);
  CHECK(p.kind==1 && p.dungeon==1 && p.needHealers==1);
  p = ParseGroupPost("need 2 dps lfm sm", d);
  CHECK(p.kind==1 && p.needDamage==2 && p.missing==2);
  p = ParseGroupPost("lfg", d);
  CHECK(p.kind==2 && p.dungeon==-1);
  p = ParseGroupPost("looking for group ragefire", d);
  CHECK(p.kind==2 && p.dungeon==2);
  p = ParseGroupPost("anyone know where the library is", d);
  CHECK(p.kind==0);
  p = ParseGroupPost("lol self", d);
  CHECK(p.kind==0);
  p = ParseGroupPost("LF more dps for sm lib", d);
  CHECK(p.kind==1 && p.dungeon==0 && p.needDamage==1);
  std::printf("group intent: %d checks passed\n", checks); }
