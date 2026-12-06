#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

// Pure world-space motion, in Unreal centimetres. Cells stay fixed to the island:
// moving/turning the camera does not drag precipitation along with the player.
namespace WeatherParticles {
constexpr int Grid = 7, RainPerCell = 16, SnowPerCell = 8;
constexpr float CellSize = 500.0f, Height = 2400.0f;
// 64 rain emitters: P_WaterDrip caps its Spawn Rate at 10 a second, so 25 gave ~250 drops a second
// spread over the whole area - read as no rain at all in game (owner, 2026-11-02).
constexpr int RainEmitters = 64, GroundPatches = 16;
static_assert(GroundPatches <= Grid * Grid, "one puddle / snow patch per grid cell at most");
// There are more emitters than sampled columns. Additional emitters reuse the
// nearest columns, with independent particle seeds, without indexing past the grid.
inline int EmitterColumnRank(int emitter) { return emitter % (Grid * Grid); }
struct Point { float x, y, z, size, length, tilt; };
inline float Hash(uint32_t n) {
    n ^= n >> 16; n *= 0x7feb352du; n ^= n >> 15; n *= 0x846ca68bu; n ^= n >> 16;
    return float(n & 0xffffff) / 16777216.0f;
}
inline uint32_t Seed(int x, int y, int index) {
    return uint32_t(x)*73856093u ^ uint32_t(y)*19349663u ^ uint32_t(index+1)*83492791u;
}
inline float Wrap(double value, float range) {
    auto r = std::fmod(value, double(range)); return float(r < 0 ? r + range : r);
}
inline int Cell(float value) { return int(std::floor(value / CellSize)); }
inline Point Sample(int cx,int cy,int index,bool snow,double time,float cameraZ,float amount,float density) {
    uint32_t seed=Seed(cx,cy,index);
    float speed=snow ? 65.0f+Hash(seed+1)*90.0f : 1600.0f+Hash(seed+1)*900.0f;
    float bottom=std::floor(cameraZ/400.0f)*400.0f-800.0f;
    // Horizontal sway is bounded inside each cell, so its roof sample stays relevant.
    float sway=snow ? 45.0f*float(std::sin(time*(0.5+Hash(seed+2))+Hash(seed+3)*6.2831853)) : 0.0f;
    float x=(cx+0.15f+Hash(seed+4)*0.70f)*CellSize+sway;
    float y=(cy+0.15f+Hash(seed+5)*0.70f)*CellSize+sway*0.3f;
    float z=bottom+Wrap(Hash(seed+6)*Height-time*speed-bottom,Height);
    float fade=std::clamp((amount*std::clamp(density,0.0f,1.0f)-Hash(seed+7))*12.0f,0.0f,1.0f);
    float size=(snow ? 2.4f+Hash(seed+8)*3.2f : 0.30f+Hash(seed+8)*0.35f)*fade;
    return {x,y,z,size,snow ? size*0.6f : (18.0f+Hash(seed+9)*23.0f)*fade,snow ? 0.0f : 0.12f};
}
// Match state, not a separate weather timer. Cosmetic coverage grows only while
// that precipitation is selected; visibility is also multiplied by the cycle fade.
inline float GroundCoverage(float value,float precipitation,float seconds) {
    float dt=std::clamp(seconds,0.0f,0.25f);
    return std::clamp(value + dt*(precipitation>0.01f ? precipitation/18.0f : -1.0f/12.0f),0.0f,1.0f);
}
inline float RainRate(float amount,float density) {
    // The authored particle parameter maps 0..10. Values above ten are clamped by the asset.
    return std::clamp(amount*std::clamp(density,0.1f,1.0f)*9.0f,0.0f,10.0f);
}
inline bool LandingVisible(float centreZ,float halfHeight,float surface) {
    return centreZ+halfHeight>surface; // reaches the surface instead of vanishing a streak-length above it
}
// Kinds that rain / snow: R rain, S snow, and the mixes (owner 2026-11-03) - B / C sunrise with rain / snow,
// E / F sunset with rain / snow, G / M night with rain / snow.
inline bool IsRainKind(char k) { return k=='R'||k=='B'||k=='E'||k=='G'; }
inline bool IsSnowKind(char k) { return k=='S'||k=='C'||k=='F'||k=='M'; }
inline float RainWeight(char previous,char current,float blend) {
    blend=std::clamp(blend,0.0f,1.0f);
    return (IsRainKind(previous) ? 1.0f-blend : 0.0f)+(IsRainKind(current) ? blend : 0.0f);
}
inline float SnowWeight(char previous,char current,float blend) {
    blend=std::clamp(blend,0.0f,1.0f);
    return (IsSnowKind(previous) ? 1.0f-blend : 0.0f)+(IsSnowKind(current) ? blend : 0.0f);
}
}
