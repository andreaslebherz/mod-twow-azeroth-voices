// Standalone test of the in-band group post pick.
// Build and run: g++ -std=c++17 -Wall -Wextra -Isrc tools/test_in_band.cpp -o /tmp/ib && /tmp/ib
#include "AzerothVoicesInBand.h"
#include <cstdio>
#include <cstdlib>
using namespace AzerothVoices;
static int checks=0;
#define CHECK(c) do{++checks; if(!(c)){std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#c);std::exit(1);}}while(0)
int main(){
  // 0 rfc 13-18 horde, 1 deadmines 17-26 alliance, 2 wc 17-24, 3 mc 58-60 raid, 4 frostmane 13-16
  std::vector<InBandDungeon> d = { {13,18,5,2,false}, {17,26,5,1,false}, {17,24,5,0,false}, {58,60,40,0,false},
    {13,16,5,0,false} };
  std::vector<InBandPoster> bots = { {14,false}, {30,false}, {16,true}, {11,false}, {60,false} };

  CHECK(DungeonFitsLevel(13, 18, 13) && DungeonFitsLevel(13, 18, 16) && !DungeonFitsLevel(13, 18, 17));
  CHECK(DungeonFitsLevel(58, 60, 60) && !DungeonFitsLevel(13, 18, 12));

  // Level 14 horde: only bot 0 (14) fits; bot 2 busy, bot 3 (11) below rfc/frostmane; rfc or frostmane.
  for (uint64_t seed = 0; seed < 200; ++seed) {
    InBandChoice c = PickInBand({14}, bots, d, true, seed);
    CHECK(c.player == 0 && c.poster == 0 && (c.dungeon == 0 || c.dungeon == 4));
  }
  // Both seen over seeds.
  bool rfc=false, fm=false;
  for (uint64_t seed = 0; seed < 200; ++seed) { int x = PickInBand({14}, bots, d, true, seed).dungeon; rfc |= x==0; fm |= x==4; }
  CHECK(rfc && fm);
  // Alliance 14: rfc is horde only.
  for (uint64_t seed = 0; seed < 100; ++seed) CHECK(PickInBand({14}, bots, d, false, seed).dungeon == 4);
  // Taken dungeons are skipped.
  std::vector<InBandDungeon> t = d; t[0].taken = true; t[4].taken = true;
  CHECK(PickInBand({14}, bots, t, true, 1).poster == -1);
  // Raids never: a level 60 player with a level 60 bot has nothing.
  CHECK(PickInBand({60}, bots, d, true, 3).dungeon == -1);
  // Two players, one without a fit: always the one with a fit.
  for (uint64_t seed = 0; seed < 100; ++seed) CHECK(PickInBand({60, 14}, bots, d, true, seed).player == 1);
  // No players.
  CHECK(PickInBand({}, bots, d, true, 5).player == -1);
  std::printf("in-band pick: %d checks passed\n", checks);
  return 0;
}
