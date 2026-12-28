// The painted shadows cast again from the level's own triangles (no Direct3D here: a level part's file in, finer light maps out)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace recast {

// a map is made 8 or 16 x as fine as the game's (cast at 4, at 8 / 16 along the edges); owner: "make the new baked lighting
// layer with 2x times resolution" = 16
inline int levels(int up) { return up == 16 ? 5 : 4; } // down to the game's own size

struct V { float x, y, z; };
struct Tri { V a, b, c; float uv[6]; int map; }; // uv in the map's texels; map: -1 another part's (it only casts)
struct Node { V lo; int left; V hi; int n; };    // n > 0: a leaf, left = its first triangle
struct Map { int w = 0, h = 0; uint64_t key = 0; std::vector<uint32_t> px; std::vector<int> tris; };
struct Stats { uint32_t rays = 0; float cast = 0, steep = 0; std::vector<float> *vis = nullptr, *g = nullptr; }; // cast, steep: share of the texels with an edge near given to each

void unpack(const uint8_t *dxt, int w, int h, std::vector<uint32_t> &px); // tests: a level back to 0xAARRGGBB
uint64_t key_of(const uint32_t *px, size_t n); // a map's contents: 0xAARRGGBB, row after row

struct World {
    std::vector<Tri> tris;
    std::vector<Node> nodes;
    std::vector<Map> maps;
    // the parts' files; the first one's maps are taken, the others only cast. false: nothing usable in it
    bool load(const std::vector<std::wstring> &files);
    // maps[i] up (8, 16) x as fine, DXT5, every level one after the other (22 MB for a 256 map at 16). sun: direction and strength; lamps: place and strength. Any number of threads at once
    void make(size_t i, const float sun[4], const float (*lamps)[4], int nlamps, int up, std::vector<uint8_t> &out, Stats *st = nullptr) const;
    bool hit(V o, V d, float tmin, float tmax) const;

private:
    void split(std::vector<V> &cen, std::vector<int> &ix, int k, int first, int n);
};

} // namespace recast
