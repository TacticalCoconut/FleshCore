#include "chunknif.h"
#include "blobs.h"
#include "redraw_bits.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <map>
#include <unordered_map>
#include <utility>

namespace chunknif {

static int   g_skinShader = 0;
static bool  g_debris = false;
static bool  g_haveTint = false;
static float g_tint[3] = {1.0f, 1.0f, 1.0f};
// A multiplier on the vertex colour their tint becomes (SkinVertexColour,
// below). 1.0 is the default and the expected answer; it stays a config number
// so a piece can be nudged without a rebuild. It cannot take a channel past
// white.
static float g_tintGain = 1.0f;
// AND THE WAY OUT, WITHOUT A REBUILD.
//
// A rigid shape that declares a channel the engine dislikes does not draw
// wrong -- it never builds, and nothing spawns at all, silently. That is the
// failure this file has already been bitten by twice (the shader length, then
// SLSF1_Skinned), and it is the reason a new vertex channel gets an off
// switch that lives in the config rather than in the source. A gain of zero
// or less in the cfg's S line turns the colour lane off: the pieces go back to
// the bytes they had before vertex tinting, and a rigid piece does not take
// the skin-tint block either, which needs the lane.
static bool  g_vcTint = true;
static BuildStat g_lastBuild;
// The fallback if the config does not say. NOT the Dismembering Framework
// atlas any more: a chunk's inner face and wall band are mapped by distance
// and tiled, and that atlas is 19.8% near-white, so tiling across it painted
// blank background onto the meat.
static std::string g_goreD = "Textures\\FleshCore\\flesh_muscle.dds";
static std::string g_goreN = "Textures\\FleshCore\\flesh_muscle_n.dds";

// THE FACE AND ITS ACCESSORIES (cfg FT). Set once, from LoadConfig, before
// the forge thread exists; all zero is every piece's bytes as before the row.
static int g_faceMaps = 0, g_faceHair = 0, g_faceCutout = 0, g_faceNormals = 0, g_faceDedup = 0;
void SetFaceLook(int maps, int hair, int cutout, int normals, int dedup)
{
    g_faceMaps    = (maps    == 1) ? 1 : 0;
    g_faceHair    = (hair >= 0 && hair <= 2) ? hair : 0;
    g_faceCutout  = (cutout  == 1) ? 1 : 0;     // mode 2 (live alpha) waits for the probe
    g_faceNormals = (normals == 1) ? 1 : 0;
    g_faceDedup   = (dedup   == 1) ? 1 : 0;
}
static bool EndsWithI(const std::string& s, const char* suffix)
{
    const std::size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i)
        if (char(std::tolower(static_cast<unsigned char>(s[s.size() - n + i]))) != suffix[i]) return false;
    return true;
}
static bool EqualI(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}
bool FaceGenTexOK(const std::vector<std::string>& t)
{
    if (t.size() < 8) return false;
    for (int k : { 0, 1, 2, 3, 6, 7 }) if (t[std::size_t(k)].empty()) return false;
    // The detail slot must not be a map that belongs elsewhere: the body's
    // subsurface map has come back at index 3, and eyes have shown _sk there.
    // A subsurface map in a FaceGen detail slot is the old wash-out.
    const std::string& d = t[3];
    if (EndsWithI(d, "_sk.dds") || EndsWithI(d, "_s.dds") || EndsWithI(d, "_msn.dds")) return false;
    if (EqualI(d, t[0]) || EqualI(d, t[1]) || EqualI(d, t[2])) return false;
    std::string s6 = t[6];
    for (char& ch : s6) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s6.find("facetint") != std::string::npos;
}
void SetSkinShader(int m) { g_skinShader = (m == 1) ? 1 : 0; }
BuildStat LastBuild() { return g_lastBuild; }
void SetTintGain(float g)
{
    g_vcTint   = (g > 0.0f);
    g_tintGain = (g > 0.05f && g < 8.0f) ? g : 1.0f;
}
void SetDebris(bool on) { g_debris = on; }
void SetSkinTint(const float rgb[3])
{
    g_haveTint = rgb != nullptr;
    if (rgb) { g_tint[0] = rgb[0]; g_tint[1] = rgb[1]; g_tint[2] = rgb[2]; }
    else     { g_tint[0] = g_tint[1] = g_tint[2] = 1.0f; }
}
// THE UNIQUENESS NUDGE (cfg S column 4). Off: the skin-tint block is written
// byte for byte as before. On: each Build gives its type-5 blocks -- their
// skin's and, with FT col 2 = 2, a feature-5 accessory's -- a uvOffset.x
// of a fraction of a texel (2^-24 .. 2^-14 UV), different from the last 1023
// builds, so a material key that ignores the tint but covers uvOffset cannot
// merge two pieces. The type-6 hair-tint block is not nudged. Block length
// and flags are unchanged. g_uniqSeq is
// stepped only by Build, which has one caller (the forge thread).
static bool g_uniqSkin = false;
static std::uint32_t g_uniqSeq = 0;
void SetUniqueSkin(bool on) { g_uniqSkin = on; }
// THE GAME'S SKIN SHADER DOES NOT MULTIPLY THE TEXTURE BY THEIR TINT. IT BLENDS.
//
// Read out of the game's own lighting shaders, a skin-tint material's colour is
//
//     K * (b*b + 2*b*t*(1 - b))        K = (1.01171875, 0.99609375, 1.01171875)
//
// per channel, b the diffuse texel and t their tint. A tint of one half leaves
// the texture as it is; a lighter one brightens it and a darker one darkens it.
// A vertex colour on the ordinary lighting shader is a plain multiply, b*v, so
// writing the tint itself there darkens every piece. Skin textures are dark, a
// texel about a third, and a pale body, tint (206,205,204), then drops pieces
// little more than half as bright as it is.
//
// The multiplier that reproduces the blend is the blend divided by b:
//
//     v = K * (2t + b*(1 - 2t))
//
// which still depends on the texel. kSkinTexel is a typical one: the mean
// skin texel of one common pair of body textures. For a dark tint the piece
// then matches them where the texture is near that mean, with a little less
// contrast than the body elsewhere; a body texture much lighter or darker
// than it drifts by that ratio.
//
// What a vertex colour cannot do is brighten: for a channel whose tint is
// above one half, v is more than one and the byte stops at 255. With all
// three stopped the piece wears the plain texture, about two thirds of a pale
// body's brightness; with only some, its hue shifts as well. The skin block
// (cfg S 1) has no such limit.
static const float kSkinBlendK[3] = { 1.01171875f, 0.99609375f, 1.01171875f };
static const float kSkinTexel[3]  = { 0.32f, 0.26f, 0.24f };
static inline float SkinVertexColour(int k)
{
    return kSkinBlendK[k] * (2.0f * g_tint[k] + kSkinTexel[k] * (1.0f - 2.0f * g_tint[k]));
}
// How many bind-space units one tile of the flesh texture covers. The gore
// textures are made tileable on purpose, so a coordinate past the edge
// wraps cleanly instead of clamping -- which is what lets a wall band be
// mapped by real distance rather than squeezed into [0,1].
static const float kGoreTile = 24.0f;
static float g_cell = 6.0f;
void SetCellSize(float c) { g_cell = (c > 0.5f && c < 64.0f) ? c : 6.0f; }
void SetGoreTextures(const std::string& d, const std::string& n) { g_goreD = d; g_goreN = n; }

static float HalfToFloat(std::uint16_t h)
{
    const int s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v;
    // The e == 0 branch equals std::ldexp(float(m), -24), and the normal branch equals
    // std::ldexp(float(m + 1024), e - 25): both exact, without the library call (the
    // normal branch writes the float's bits directly).
    if (e == 0)       v = float(m) * (1.0f / 16777216.0f);
    else if (e == 31) v = m ? NAN : INFINITY;
    else {
        const std::uint32_t bits = (std::uint32_t(e + 112) << 23) | (std::uint32_t(m) << 13);
        std::memcpy(&v, &bits, 4);
    }
    return s ? -v : v;
}

void PosOf(const std::uint8_t* rec, std::uint64_t desc, float out[3])
{
    if (((desc >> 8) & 0xF) == 2) {
        const std::uint16_t* h = reinterpret_cast<const std::uint16_t*>(rec);
        out[0] = HalfToFloat(h[0]); out[1] = HalfToFloat(h[1]); out[2] = HalfToFloat(h[2]);
    } else {
        std::memcpy(out, rec, 12);
    }
}

// float -> IEEE binary16. The values written through this are NOT confined to
// [0,1] -- a band that is tiled runs off the edge of the texture on purpose --
// so it must handle the whole range rather than clamping.
static inline std::uint16_t HalfOf(float f)
{
    std::uint32_t bits; std::memcpy(&bits, &f, 4);
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const std::int32_t  exp  = std::int32_t((bits >> 23) & 0xFF) - 127 + 15;
    const std::uint32_t man  = bits & 0x7FFFFFu;
    if (exp <= 0)  return std::uint16_t(sign);
    if (exp >= 31) return std::uint16_t(sign | 0x7BFFu);
    return std::uint16_t(sign | (std::uint32_t(exp) << 10) | (man >> 13));
}

static inline std::uint32_t SkinOff(std::uint64_t d) { return std::uint32_t((d >> 28) & 0xF) * 4u; }
static inline std::uint32_t UVOff(std::uint64_t d)   { return std::uint32_t((d >> 8) & 0xF) * 4u; }

// ============================== WHERE A VERTEX COLOUR LIVES, MEASURED ========
//
// The vertex descriptor packs a byte offset per channel, one nibble each,
// each holding offset/4. Three of those nibbles were already established
// here by use: n0 = vertex size, n2 = UV, n7 = skinning data. The COLOUR
// nibble was not known, and no colours were written until it was
// measured. This is that measurement.
//
// Two shipping meshes, read off disk, both carrying vertex colours:
//
//  1. Bethesda's own `dwermsmcounterhalf01byoh.nif` shape 7 --
//     desc 0003B00007650408, nibbles (n0..n7) 8,0,4,0,5,6,7,0
//       n0=8 -> stride 32       dataSize 3318 == 87*32 + 89*6, exact
//       n2=4 -> UV      @16     first halves 0x3C00/0x0000 = 1.0/0.0
//       n4=5 -> normal  @20     modal bytes 127,127,255,127 = +Z
//       n5=6 -> tangent @24
//       n6=7 -> ????    @28     TWO distinct values in 87 vertices,
//                               255,255,255,255 and 128,124,113,255 --
//                               alpha pinned at 255 in both. That is a
//                               vertex COLOUR lane and nothing else: an
//                               ambient-occlusion darkening on part of the
//                               mesh. No other lane in the record behaves
//                               remotely like it.
//       n7=0 -> unskinned, and the shape's skin reference is -1.
//
//  2. A skinned armour mesh, shape 26 -- desc 0007B0008765040B, which is the
//     disambiguating case because it has colours AND skinning at once:
//       n0=B -> stride 44   n6=7 -> colour @28   n7=8 -> skin @32
//     and 32 + 12 (four half weights + four bone indices) = 44 closes the
//     record exactly. Colour and skinning are different nibbles, colour is
//     n6, skinning is n7 -- which is the same n7 this file has always used.
//
// So: COLOUR OFFSET IS NIBBLE 6, bits 24-27, holding offset/4. The flag bit
// was already proven: VF_COLORS is bit 49 (kMeatDesc's flags decode as
// Vertex|UV|Normal|Tangent|Skinned at bits 44+, and RigidDesc clears bit 50
// for SKINNED).
static inline std::uint32_t ColOff(std::uint64_t d) { return std::uint32_t((d >> 24) & 0xF) * 4u; }

// Give a descriptor a vertex-colour channel of four bytes at `at`, which for
// a rigid record is the old skinning offset -- i.e. the end of the record,
// exactly where the counter mesh above carries its own.
//
// BOTH DESCRIPTORS THIS PRODUCES HAVE A SHIPPING PRECEDENT. Checked by
// arithmetic:
//
//   meat  RigidDesc(kMeatDesc)      = 0001B00000650407  (stride 28)
//         WithColour(that, 28)      = 0003B00007650408
//                                   == the counter mesh above, to the nibble.
//
//   skin  this body's skin shells carry no normals at all (see the meat
//         format note below), so rigid they are stride 20 and coloured
//                                   = 0002300005000406  (stride 24, col @20)
//         which is that armour mesh's shape 33, 0006300065000409, with SKINNED
//         cleared and the skin block gone: the same channel set, the same
//         UV at 16 and the same colour at 20.
//
// Both layouts are a shipping one minus the skeleton.
static inline std::uint64_t WithColour(std::uint64_t d, std::uint32_t at)
{
    d &= ~(std::uint64_t(0xF) << 24);                       // n6: colour offset
    d |=  (std::uint64_t((at / 4u) & 0xFu) << 24);
    d &= ~std::uint64_t(0xF);                               // n0: vertex size
    d |=   std::uint64_t(((at + 4u) / 4u) & 0xFu);
    d |=  (std::uint64_t(1) << 49);                         // VF_COLORS
    return d;
}

// ==================================================== A PIECE HAS NO SKELETON
//
// WHY THIS EXISTS, IN BYTES.
//
// A forged piece is a rigid object. It falls, it bounces, it lies on the floor;
// nothing about it ever bends. Yet the skinned format gives every one of them a
// full skinning rig: a NiSkinInstance, a NiSkinData with a weight per vertex,
// and a NiSkinPartition that carries the vertex buffer AGAIN alongside a bone
// palette, a vertex map and sixteen bytes of bone weights per vertex. Counted
// against the meat format, one vertex costs
//
//     40 (record) + 2 (vertex map) + 16 (weights) + 4 (indices) + 6 (skin data)
//   = 68 bytes,
//
// of which 28 exist to describe a skeleton with exactly one bone in it, at
// weight one, for every vertex. Dropping the skinning and dropping the twelve
// bytes of per-vertex skin data out of the record itself takes that to 28 --
// two and a half times smaller, before the block count falls from six per
// shape to three.
//
// A piece that loses the race to open its own
// file never appears at all, and file size decides that race. It is
// also what makes TRUE DISMEMBERMENT possible: a severed torso is a hundred
// and thirty cells, and at the old cost it came to seven megabytes.
//
// THE ONE TRAP, AND IT IS RECORDED BECAUSE IT WAS ALREADY FALLEN INTO ONCE.
// An earlier unskinned attempt failed because the vertex
// DESCRIPTOR still declared SKINNED while the shape's skin reference said -1.
// The descriptor is not decoration: the engine sizes and walks the vertex
// buffer from it. So the strip rewrites the descriptor as well --
//
//   nibble 0 = vertexSize/4        -> the smaller record
//   nibble 7 = skinning offset/4   -> zero, there is none
//   bit  50  = SKINNED             -> clear
//
// -- and the skin block is the LAST field of both formats this body uses
// (32-byte skin: skin at 20; 40-byte meat: skin at 28), so the smaller record
// is the same bytes with the tail cut off and nothing moves.
//
// Verified against three shipping unskinned meshes (markerx, marker_current01,
// marker_guardmarker): skin ref -1, nibble 7 zero, no SKINNED bit, and
// dataSize == nV*vertexSize + nT*6 exact on all three.
static int g_rigid = 1;
void SetRigid(int on) { g_rigid = on ? 1 : 0; }
// NO DECALS on the pieces: NiAVObject flag bit 10 (1024, "No Decals"
// in NifSkope's flag editor; clib NiAVObject::Flag::kNoDecals) written into
// every shape's header, so the engine's blood splash near a piece on the
// floor does not project itself over a hundred thousand triangles of it.
static bool g_noDecals = false;
void SetNoDecals(bool on) { g_noDecals = on; }

// Can this shape's record lose its skin block without anything else moving?
static inline bool Strippable(std::uint64_t desc, std::uint32_t vsize)
{
    const std::uint32_t so = SkinOff(desc);
    // HALF POSITIONS CANNOT TAKE THE REBASE. A rigid shape has no bone to
    // carry it onto its own origin, so its positions are rewritten in place --
    // twelve bytes of float32 straight over the first twelve of the record.
    // On a half-position layout (UV nibble 2, position three halves at 0) that
    // is six bytes of position and six bytes of whatever comes after it,
    // silently corrupted. Nothing on this body uses that layout, which is
    // why it would never have been noticed.
    if (UVOff(desc) == 8) return false;
    return so >= 16 && so + 12 == vsize && ((desc >> 44) & 0x40u) != 0;
}

static inline std::uint64_t RigidDesc(std::uint64_t desc)
{
    const std::uint32_t so = SkinOff(desc);          // = the new vertex size
    std::uint64_t d = desc;
    d &= ~(std::uint64_t(0xF) << 28);                // nibble 7: no skinning data
    d &= ~std::uint64_t(0xF);                        // nibble 0: vertex size
    d |= std::uint64_t((so / 4u) & 0xFu);
    d &= ~(std::uint64_t(1) << 50);                  // flags bit 6 (0x40): SKINNED
    return d;
}

// ------------------------------------------------------- the meat format
//
// WHY MEAT NEEDS A DIFFERENT VERTEX FORMAT FROM SKIN.
//
// This body's skin records carry no normal at all -- measured, bytes 12-15 of
// every one of them are zero, and the description says so: stride 32, flags
// Vertex|UVs|Skinned. Skin can afford that because its shader is Skin Tint
// with SLSF1_Model_Space_Normals, and a model-space map hands the pixel
// shader an absolute direction per texel; the geometry is never asked which
// way it faces.
//
// Meat cannot afford it. Meat is UV-mapped by distance onto a tiled gore
// texture, so their model-space map lights a chunk by whatever square inch of
// their skin the tiled coordinate happens to land on. Faces pointing at the
// camera come out shaded as though they pointed away: flat, dark, and
// see-through-looking -- which is how the pieces looked in play.
//
// Dismembering Framework's own gore limb settles it. In ONE file it ships
// skin at stride 32 with Skin Tint and an msn, and meat at STRIDE 40 --
// desc 0005B0007065040A, Vertex|UVs|Normals|Tangents|Skinned -- with a
// Default shader and a TANGENT-space _n. Its stored normals agree with its
// own geometry to a mean dot of 0.997 and its weights sum to exactly 1.000.
// Both formats are measured out of that file.
//
//   0  float3 position     12 float  bitangent.x   16 half2 uv
//   20 ubyte3 normal +  ubyte bitangent.y
//   24 ubyte3 tangent + ubyte bitangent.z
//   28 half4  weights      36 ubyte4 bone indices
static const std::uint64_t kMeatDesc = 0x0005B0007065040AULL;
static const std::uint32_t kMeatVS   = 40;

// A colour channel to the byte a vertex colour holds, cut off at both ends.
static inline std::uint8_t Byte255(float v)
{
    float x = v * 255.0f;
    if (x < 0.0f)   x = 0.0f;
    if (x > 255.0f) x = 255.0f;
    return std::uint8_t(x + 0.5f);
}
// More than the byte can hold, by over half a step: Byte255 stops it at white.
static inline bool OverWhite(float v) { return v * 255.0f > 255.5f; }

static inline std::uint8_t SNorm(float v)
{
    float x = (v * 0.5f + 0.5f) * 255.0f;
    if (x < 0.0f) x = 0.0f;
    if (x > 255.0f) x = 255.0f;
    return std::uint8_t(x + 0.5f);
}

// Rewrite one shape's records into the meat format, keeping its skinning and
// its UVs and giving it the normals it never had. Position, UV, weights and
// bone indices come out of the record it already carries; the frame is built
// from the shape's own triangles and its own UVs, so it is right for the
// geometry as it stands AFTER any offsetting, not as it stood before.
static void ToMeat(Shape& s)
{
    if (!s.vsize || s.desc == kMeatDesc) return;
    const std::uint32_t nV = std::uint32_t(s.vdata.size() / s.vsize);
    const std::uint32_t nT = std::uint32_t(s.tris.size() / 3);
    if (!nV || !nT) return;
    const std::uint32_t uvo = UVOff(s.desc), sko = SkinOff(s.desc);
    const bool haveUV = uvo && uvo + 4 <= s.vsize;
    const bool haveSk = sko && sko + 12 <= s.vsize;

    std::vector<float> P(std::size_t(nV) * 3), UV(std::size_t(nV) * 2, 0.0f);
    for (std::uint32_t v = 0; v < nV; ++v) {
        const std::uint8_t* r = s.vdata.data() + std::size_t(v) * s.vsize;
        PosOf(r, s.desc, &P[std::size_t(v)*3]);
        if (haveUV) {
            std::uint16_t h[2]; std::memcpy(h, r + uvo, 4);
            UV[std::size_t(v)*2]   = HalfToFloat(h[0]);
            UV[std::size_t(v)*2+1] = HalfToFloat(h[1]);
        }
    }
    std::vector<float> N(std::size_t(nV) * 3, 0.0f), T(std::size_t(nV) * 3, 0.0f);
    for (std::uint32_t f = 0; f < nT; ++f) {
        const std::uint16_t a = s.tris[f*3], b = s.tris[f*3+1], c = s.tris[f*3+2];
        if (a >= nV || b >= nV || c >= nV) continue;
        const float* A = &P[std::size_t(a)*3];
        const float* B = &P[std::size_t(b)*3];
        const float* C = &P[std::size_t(c)*3];
        const float e1[3] = { B[0]-A[0], B[1]-A[1], B[2]-A[2] };
        const float e2[3] = { C[0]-A[0], C[1]-A[1], C[2]-A[2] };
        const float fn[3] = { e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2],
                              e1[0]*e2[1]-e1[1]*e2[0] };
        const float d1[2] = { UV[std::size_t(b)*2]-UV[std::size_t(a)*2],
                              UV[std::size_t(b)*2+1]-UV[std::size_t(a)*2+1] };
        const float d2[2] = { UV[std::size_t(c)*2]-UV[std::size_t(a)*2],
                              UV[std::size_t(c)*2+1]-UV[std::size_t(a)*2+1] };
        const float den = d1[0]*d2[1] - d2[0]*d1[1];
        const float rr = (std::fabs(den) > 1e-12f) ? 1.0f/den : 0.0f;
        const float tg[3] = { (e1[0]*d2[1] - e2[0]*d1[1]) * rr,
                              (e1[1]*d2[1] - e2[1]*d1[1]) * rr,
                              (e1[2]*d2[1] - e2[2]*d1[1]) * rr };
        for (std::uint16_t v : { a, b, c })
            for (int k = 0; k < 3; ++k) {
                N[std::size_t(v)*3 + k] += fn[k];
                T[std::size_t(v)*3 + k] += tg[k];
            }
    }
    std::vector<std::uint8_t> out(std::size_t(nV) * kMeatVS, 0);
    for (std::uint32_t v = 0; v < nV; ++v) {
        float* n = &N[std::size_t(v)*3];
        float L = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
        if (L > 1e-12f) { n[0]/=L; n[1]/=L; n[2]/=L; } else { n[0]=0; n[1]=0; n[2]=1; }
        float* t = &T[std::size_t(v)*3];
        const float d = t[0]*n[0] + t[1]*n[1] + t[2]*n[2];
        t[0] -= n[0]*d; t[1] -= n[1]*d; t[2] -= n[2]*d;
        L = std::sqrt(t[0]*t[0] + t[1]*t[1] + t[2]*t[2]);
        if (L > 1e-9f) { t[0]/=L; t[1]/=L; t[2]/=L; }
        else {                                   // no usable UV: any perpendicular
            const float a[3] = { std::fabs(n[0]) > 0.9f ? 0.0f : 1.0f, 0.0f,
                                 std::fabs(n[0]) > 0.9f ? 1.0f : 0.0f };
            const float dd = a[0]*n[0] + a[1]*n[1] + a[2]*n[2];
            t[0] = a[0]-n[0]*dd; t[1] = a[1]-n[1]*dd; t[2] = a[2]-n[2]*dd;
            L = std::sqrt(t[0]*t[0] + t[1]*t[1] + t[2]*t[2]);
            if (L > 1e-9f) { t[0]/=L; t[1]/=L; t[2]/=L; }
        }
        const float bt[3] = { n[1]*t[2]-n[2]*t[1], n[2]*t[0]-n[0]*t[2], n[0]*t[1]-n[1]*t[0] };
        std::uint8_t* o = out.data() + std::size_t(v) * kMeatVS;
        std::memcpy(o, &P[std::size_t(v)*3], 12);
        std::memcpy(o + 12, &bt[0], 4);
        if (haveUV) {
            const std::uint16_t h[2] = { HalfOf(UV[std::size_t(v)*2]),
                                         HalfOf(UV[std::size_t(v)*2+1]) };
            std::memcpy(o + 16, h, 4);
        }
        o[20] = SNorm(n[0]); o[21] = SNorm(n[1]); o[22] = SNorm(n[2]); o[23] = SNorm(bt[1]);
        o[24] = SNorm(t[0]); o[25] = SNorm(t[1]); o[26] = SNorm(t[2]); o[27] = SNorm(bt[2]);
        if (haveSk) {
            const std::uint8_t* r = s.vdata.data() + std::size_t(v) * s.vsize;
            std::memcpy(o + 28, r + sko, 8);         // four half weights
            std::memcpy(o + 36, r + sko + 8, 4);     // four bone indices
        } else {
            const std::uint16_t one = HalfOf(1.0f);
            std::memcpy(o + 28, &one, 2);
        }
    }
    s.vdata.swap(out);
    s.desc = kMeatDesc;
    s.vsize = kMeatVS;
}

// BLOODY() IS NOT CALLED: the blood is the engine's own (see Build). What it does:
//
// The outer face of a shard is their skin, and skin that has just been torn off
// a body is not clean. A second sheet is laid over each skin patch: the same
// vertices pushed 0.18 units out along their own computed normals, wearing the
// splatter texture through an alpha blend -- two thirds blood, one third hole,
// so the skin reads through between the smears. ToMeat has already done the
// hard part by then: real per-vertex normals derived from the geometry, a
// tangent frame for the splatter's own normal map, and the source skinning
// carried across so the shell is re-skinned to the shard's one bone with
// everything else.
static const char* kBloodD = "Textures\\FleshCore\\blood_splat.dds";
static const char* kBloodN = "Textures\\FleshCore\\blood_splat_n.dds";
[[maybe_unused]] static void Bloody(std::vector<Shape>& shapes)
{
    std::vector<Shape> add;
    for (const Shape& src : shapes) {
        if (!src.skin || !src.vsize) continue;
        if (UVOff(src.desc) == 8) continue;          // half positions: leave it
        Shape sh = src;
        ToMeat(sh);
        if (sh.desc != kMeatDesc) continue;          // conversion refused
        const std::uint32_t nV = std::uint32_t(sh.vdata.size() / kMeatVS);
        for (std::uint32_t v = 0; v < nV; ++v) {
            std::uint8_t* r = sh.vdata.data() + std::size_t(v) * kMeatVS;
            float p[3]; std::memcpy(p, r, 12);
            for (int a = 0; a < 3; ++a)
                p[a] += (float(r[20 + a]) / 127.5f - 1.0f) * 0.18f;
            std::memcpy(r, p, 12);
        }
        sh.name = src.name + "x";
        sh.skin = false;                             // plain shader, tangent maps
        sh.solid = true;                             // never rinded
        sh.blood = true;
        sh.tex = { kBloodD, kBloodN };
        add.push_back(std::move(sh));
    }
    for (Shape& a : add) shapes.push_back(std::move(a));
}

// 3x3 symmetric eigen-decomposition by cyclic Jacobi. Thirty sweeps is far
// more than a 3x3 needs and costs nothing at these sizes.
static void Jacobi3(double a[3][3], double E[3][3])
{
    E[0][0] = E[1][1] = E[2][2] = 1;
    E[0][1] = E[0][2] = E[1][0] = E[1][2] = E[2][0] = E[2][1] = 0;
    for (int sweep = 0; sweep < 30; ++sweep) {
        int p = 0, q = 1;
        if (std::fabs(a[0][2]) > std::fabs(a[p][q])) { p = 0; q = 2; }
        if (std::fabs(a[1][2]) > std::fabs(a[p][q])) { p = 1; q = 2; }
        if (std::fabs(a[p][q]) < 1e-9) break;
        const double th = 0.5 * std::atan2(2 * a[p][q], a[q][q] - a[p][p]);
        const double c = std::cos(th), s = std::sin(th);
        double R[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
        R[p][p] = c; R[q][q] = c; R[p][q] = s; R[q][p] = -s;
        double T[3][3];
        for (int r = 0; r < 3; ++r) for (int c2 = 0; c2 < 3; ++c2)
            T[r][c2] = R[0][r]*a[0][c2] + R[1][r]*a[1][c2] + R[2][r]*a[2][c2];
        for (int r = 0; r < 3; ++r) for (int c2 = 0; c2 < 3; ++c2)
            a[r][c2] = T[r][0]*R[0][c2] + T[r][1]*R[1][c2] + T[r][2]*R[2][c2];
        for (int r = 0; r < 3; ++r) {
            const double e0 = E[r][0]*R[0][0] + E[r][1]*R[1][0] + E[r][2]*R[2][0];
            const double e1 = E[r][0]*R[0][1] + E[r][1]*R[1][1] + E[r][2]*R[2][1];
            const double e2 = E[r][0]*R[0][2] + E[r][1]*R[1][2] + E[r][2]*R[2][2];
            E[r][0] = e0; E[r][1] = e1; E[r][2] = e2;
        }
    }
}

// ------------------------------------------------------------------ the writer
//
// Every value this file emits goes through here, little-endian, no padding.
//
// avxform() is one NiAVObject header: flags, translation, rotation, scale. Its
// two constants are MEASURED -- read straight out of a chunk this
// code had already written and the parser had already accepted: 56 bytes, with
// flags 0x0008000E, a zero translation, an identity rotation and unit scale.
struct W {
    std::vector<std::uint8_t> b;
    void raw(const void* p, std::size_t n) {
        const std::uint8_t* q = static_cast<const std::uint8_t*>(p);
        b.insert(b.end(), q, q + n);
    }
    void u8(std::uint8_t v)   { b.push_back(v); }
    void u16(std::uint16_t v) { raw(&v, 2); }
    void u32(std::uint32_t v) { raw(&v, 4); }
    void u64(std::uint64_t v) { raw(&v, 8); }
    void i32(std::int32_t v)  { raw(&v, 4); }
    void f32(float v)         { raw(&v, 4); }
    void ident9() { for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) f32(r == c ? 1.0f : 0.0f); }
    // Runs written in one resize: the same bytes the per-element calls write.
    void seq16(std::uint32_t n) {
        const std::size_t at = b.size();
        b.resize(at + 2 * std::size_t(n));
        for (std::uint32_t i = 0; i < n; ++i) { const std::uint16_t x = std::uint16_t(i); std::memcpy(b.data() + at + 2 * std::size_t(i), &x, 2); }
    }
    void rep(const void* p, std::size_t len, std::size_t times) {
        const std::size_t at = b.size();
        b.resize(at + len * times);
        for (std::size_t i = 0; i < times; ++i) std::memcpy(b.data() + at + i * len, p, len);
    }
    void avxform(std::uint32_t extraFlags = 0) {
        u32(0x0008000Eu | extraFlags);
        f32(0); f32(0); f32(0);
        ident9();
        f32(1.0f);
    }
};

// ------------------------------------------------------------------- solidify
//
// WHY A CAP WAS NEVER GOING TO BE ENOUGH.
//
// A chunk is a patch of the body's SHELL: a surface, zero units thick. Skyrim
// draws a surface from one side only, so a dropped piece was visible from
// outside and simply absent from behind -- you looked straight through where
// it was. The old fix fanned a lid across each open boundary, but a lid is
// another zero-thickness surface, so it inherited the same problem and
// only moved it.
//
// The cure is thickness. Each patch gets:
//   * its OUTER surface, untouched, still wearing their skin and their UVs;
//   * an INNER surface -- the same vertices pushed back along the local
//     surface normal and wound the other way, so it faces into the piece;
//   * a WALL BAND stitched between the two around every open edge, which is
//     the cut face of the piece and is textured as meat.
// Together those close a volume. A closed volume shows a front face to a
// viewer standing anywhere, which is what "visible from any angle" means when
// backface culling is on -- no double-sided trickery, no lids, no planes.
//
// Anything nested INSIDE that volume is then unreachable by any camera, so the
// deeper layer shells a wound carried along are dropped rather than written:
// they cost a third of the file each and cannot be seen through solid flesh.
static const float kSolidMax = 3.0f, kSolidMin = 0.6f, kSolidFrac = 0.35f;
// THE SKIN SLAB ON A PIECE THAT ALREADY HAS MEAT BEHIND IT IS NOT A 0.8 RIND.
//
// A deeper offset drives the skin through the
// lumps it is draped over, and that does not matter in the
// slightest, because both are opaque meat and the intersection is inside the
// solid. What DOES matter was measured off the game's own output: the fill only
// begins 0.80 under their skin and sits on a 2.0 grid, so a wound cell at the
// surface holds skin and almost nothing else, and a 0.8 rind over twenty units
// of patch is a 25:1 slab -- a sheet of paper landing on the
// floor. So the slab gets the same budget a piece cut out of a hollow body
// gets: as deep as the per-vertex safe march allows, capped by the
// piece's own size and by half a lattice cell.
#ifndef FC_SOLID_KEEP
#define FC_SOLID_KEEP 0.50f
#endif
// How far a triangle may swing from the way it started before a step is
// refused: 0.5 is sixty degrees. This is the whole anti-inversion mechanism --
// there is no thickness constant to tune against curvature any more.
static const float kSolidKeep = FC_SOLID_KEEP;
// HOW MANY SHAPES A CHUNK MAY CARRY. Build() refuses a chunk over this (the
// note there says why 128), and Solidify() stops rinding shells short of it
// rather than tripping it.
static const std::size_t kShapeCeiling = 128;

static void Solidify(std::vector<Shape>& shapes, bool rindWorn)
{
    if (shapes.empty()) return;

    // WHAT A FILLED BODY CHANGES HERE.
    //
    // Everything below exists to fake thickness for a piece cut out of a
    // hollow bag. A body that has been filled hands over closed boxes instead:
    // a chunk of them arrives as a solid, with meat and bone already inside it
    // and every face already wound the right way. Those shapes are left
    // untouched -- offsetting a box would drive its own six faces through each
    // other -- and the deeper layers are KEPT rather than dropped, because
    // here they ARE the volume rather than a shell hiding inside one.
    //
    // Their skin is still a surface, and it still ends in a rim at the cut. It
    // gets a thin rind so there is no gap to see between the skin and the meat
    // behind it -- thin on purpose, because a deep offset would drive it
    // straight through the boxes it is draped over.
    bool anySolid = false, bodySkin = false;
    for (const Shape& s : shapes) {
        if (s.solid) anySolid = true;
        if (s.skin && !s.face) bodySkin = true;
    }

    if (!anySolid) {
        int outer = 99;
        for (const Shape& s : shapes) if (s.layer < outer) outer = s.layer;
        std::vector<Shape> keep;
        for (Shape& s : shapes)
            if (s.layer == outer || s.layer == 0 || s.layer == 4)
                keep.push_back(std::move(s));
        if (keep.empty()) return;
        shapes.swap(keep);
    }

    // WHICH SHELLS GET THE RIND.
    //
    // Their skin, always. With their body's skin in the piece, the skin and
    // only the skin: clothing over skin is left alone -- the skin under it is
    // what closes the volume. Without it: EVERY shell as well that is not
    // skin, not solid and not layer 0 -- what they wear, and any interior
    // shell that is not a filled volume. Their face is skin and is rinded as
    // skin, but it is not what closes the volume under a cuirass, a hood or
    // a helmet, so a piece whose only skin is their face rinds its shells as
    // a piece with no skin does. And a chunk that says so (Chunk::rindWorn)
    // has what they wear (layer 4) rinded beside their body's skin.
    //
    // THEIR HAIR, EYES, BROWS AND MOUTH NEVER GET ONE, in any piece. They
    // arrive as layer 0 and not skin; worn armour and clothing arrive as layer
    // 4. A hair card, an eyeball or a brow strip is not the shell of a volume,
    // and a muscle sheet behind each of them is a flesh-coloured copy of the
    // hairdo standing round their head. What closes a head piece is their
    // face, which is skin and is rinded as skin; a piece holding an accessory
    // and no skin leaves the accessory as it is.
    //
    // FIELD: a Whiterun Guard's thigh section arrived as six
    // shapes -- two merged lump solids and FOUR one-sided armour shells -- and
    // only the largest shell was extruded, so three of them were see-through
    // from inside and the section read as hollow: looking into the cut showed
    // no meat, only the far side of the armour. The skin is not in the piece
    // at all -- the slot-32 cuirass replaced the body and the interior's
    // hidden skin copy is skipped by the harvest -- so nothing else was ever
    // going to close it. A section made of ONE shell, a hand, got its rind
    // and looked right, which is why only some sections looked hollow.
    // Rinding every shell is what the targets' skin rind already does for them.
    //
    // THE CEILING. Build() refuses a chunk over kShapeCeiling shapes. A rinded
    // shell adds its inner sheet and its wall band -- and a band is a FRESH
    // SHAPE every 65,000 vertices (16,250 open edges), so a ragged shell can
    // add three or more. Nothing is booked ahead, then: the worn shells
    // are taken largest first, each one's sheet and band(s) are built and
    // COUNTED, and the first shell that would put the piece over the ceiling
    // stops the rind -- it and the smaller shells after it stay one-sided
    // rather than sinking the piece, which is the very case the ceiling
    // exists to save (Build() returns nothing, and nothing spawns). A guard's
    // section is four to six shells, a dozen or so shapes after rinding; this
    // bites only on an outfit of fifty-odd shells. Every skin shell is rinded
    // first, in index order, uncounted.
    const bool wornToo = !bodySkin || rindWorn;
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < shapes.size(); ++i)
        if (shapes[i].skin) order.push_back(i);
    if (wornToo) {
        const std::size_t firstWorn = order.size();
        for (std::size_t i = 0; i < shapes.size(); ++i) {
            const Shape& s = shapes[i];
            if (s.skin || s.solid || !s.vsize) continue;
            if (s.layer == 0) continue;               // their hair, eyes, brows, mouth: never rinded
            if (bodySkin && s.layer != 4) continue;   // beside their body's skin, only what they wear joins the rind
            if (s.vdata.size() / s.vsize < 3 || s.tris.size() < 3) continue;
            if (UVOff(s.desc) == 8) continue;         // half positions: the loop below cannot author it either
            order.push_back(i);
        }
        std::sort(order.begin() + std::ptrdiff_t(firstWorn), order.end(), [&](std::size_t x, std::size_t y) {
            if (shapes[x].tris.size() != shapes[y].tris.size()) return shapes[x].tris.size() > shapes[y].tris.size();
            return x < y;                             // ties resolve the same way every run
        });
    }

    std::vector<Shape> add;
    for (std::size_t oi = 0; oi < order.size(); ++oi) {
        const std::size_t si = order[oi];
        const Shape& src = shapes[si];
        if (src.solid) continue;              // a box needs nothing done to it
        if (!src.vsize) continue;
        const std::uint32_t nV = std::uint32_t(src.vdata.size() / src.vsize);
        const std::uint32_t nT = std::uint32_t(src.tris.size() / 3);
        if (nV < 3 || !nT) continue;
        if (UVOff(src.desc) == 8) continue;      // half positions: cannot author

        std::vector<float> pos(std::size_t(nV) * 3);
        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
        for (std::uint32_t v = 0; v < nV; ++v) {
            PosOf(src.vdata.data() + std::size_t(v) * src.vsize, src.desc, &pos[std::size_t(v)*3]);
            for (int a = 0; a < 3; ++a) {
                const float c = pos[std::size_t(v)*3 + a];
                if (c < lo[a]) lo[a] = c;
                if (c > hi[a]) hi[a] = c;
            }
        }
        float span = 0;
        for (int a = 0; a < 3; ++a) if (hi[a] - lo[a] > span) span = hi[a] - lo[a];
        float t = kSolidFrac * span;
        if (t > kSolidMax) t = kSolidMax;
        if (t < kSolidMin) t = kSolidMin;

        // WELD BY POSITION FIRST, AND KEEP EVERYTHING BELOW WELDED.
        //
        // A body mesh carries duplicate vertices wherever its UV unwrap has a
        // seam: the same point in space with two indices, two normals and two
        // independent futures. Two things went wrong because of that, and both
        // were measured.
        //
        // The boundary of the cut was found by INDEX, so every seam counted as
        // an open edge and the band walled it -- fins standing inside the
        // solid, tens of thousands of triangles of them.
        //
        // Worse, the offset march moved each copy on its own normal, so the
        // inner sheet tore open along every seam while the outer stayed whole:
        // the piece's surface normals then failed to sum to zero by 8% of its
        // own area, in 180 of 610 pieces, and no wall could close it because
        // the hole was not at the boundary at all.
        //
        // So a welded point is one point from here on: one normal, one step,
        // one decision, applied to every copy of it.
        std::vector<std::uint32_t> wid(nV);
        std::uint32_t nW = 0;
        {
            std::unordered_map<std::uint64_t, std::uint32_t> seen;
            seen.reserve(std::size_t(nV) * 2);
            for (std::uint32_t v = 0; v < nV; ++v) {
                const float* P = &pos[std::size_t(v)*3];
                const std::uint64_t k =
                      (std::uint64_t(std::uint32_t(std::lround(P[0]*512.0f))) & 0x1FFFFFull)
                    | ((std::uint64_t(std::uint32_t(std::lround(P[1]*512.0f))) & 0x1FFFFFull) << 21)
                    | ((std::uint64_t(std::uint32_t(std::lround(P[2]*512.0f))) & 0x1FFFFFull) << 42);
                auto it = seen.find(k);
                if (it == seen.end()) { wid[v] = nW++; seen.emplace(k, wid[v]); }
                else wid[v] = it->second;
            }
        }

        // Area-weighted vertex normals, off the piece's own triangles. The
        // vertex records carry no normal to borrow -- measured: bytes 12-15 of
        // this body's format are always zero -- so the geometry is the only
        // source there is for which way is "in".
        std::vector<float> nrm(std::size_t(nV) * 3, 0.0f);
        for (std::uint32_t f = 0; f < nT; ++f) {
            const std::uint16_t a = src.tris[f*3], b = src.tris[f*3+1], c = src.tris[f*3+2];
            if (a >= nV || b >= nV || c >= nV) continue;
            const float* A = &pos[std::size_t(a)*3];
            const float* B = &pos[std::size_t(b)*3];
            const float* C = &pos[std::size_t(c)*3];
            const float u[3] = { B[0]-A[0], B[1]-A[1], B[2]-A[2] };
            const float w[3] = { C[0]-A[0], C[1]-A[1], C[2]-A[2] };
            const float n[3] = { u[1]*w[2]-u[2]*w[1], u[2]*w[0]-u[0]*w[2], u[0]*w[1]-u[1]*w[0] };
            for (std::uint16_t v : { a, b, c })
                for (int k = 0; k < 3; ++k) nrm[std::size_t(v)*3 + k] += n[k];
        }
        {   // every copy of a point gets the same normal, or they part company
            std::vector<float> acc(std::size_t(nW) * 3, 0.0f);
            for (std::uint32_t v = 0; v < nV; ++v)
                for (int k = 0; k < 3; ++k)
                    acc[std::size_t(wid[v])*3 + k] += nrm[std::size_t(v)*3 + k];
            for (std::uint32_t g = 0; g < nW; ++g) {
                float* n = &acc[std::size_t(g)*3];
                const float L = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
                if (L > 1e-12f) { n[0] /= L; n[1] /= L; n[2] /= L; }
                else { n[0] = n[1] = n[2] = 0.0f; }
            }
            for (std::uint32_t v = 0; v < nV; ++v)
                std::memcpy(&nrm[std::size_t(v)*3], &acc[std::size_t(wid[v])*3], 12);
        }

        // HOW FAR A VERTEX MAY BE PUSHED, decided per vertex rather than once
        // for the piece.
        //
        // Inversion is governed by the LOCAL size of the mesh, not by how big
        // the piece is: this body carries 36,680 triangles over about 120
        // units, so its edges run around a unit, and pushing a vertex two
        // units back turns most of the surface inside out -- measured at 75%
        // of triangles flipped on the first build of this. Bounding each
        // vertex by a fraction of its own shortest edge makes the offset
        // adapt: dense, curved regions move a little, flat open ones move the
        // full thickness, and a fold where opposing faces cancel the normal
        // does not move at all.
        std::vector<float> lim(nV, 1e30f);
        std::vector<std::vector<std::uint16_t>> nb(nV);
        for (std::uint32_t f = 0; f < nT; ++f)
            for (int k = 0; k < 3; ++k) {
                const std::uint16_t a = src.tris[f*3 + k], b = src.tris[f*3 + (k+1)%3];
                if (a >= nV || b >= nV || a == b) continue;
                const float* A = &pos[std::size_t(a)*3];
                const float* B = &pos[std::size_t(b)*3];
                const float d = std::sqrt((A[0]-B[0])*(A[0]-B[0]) + (A[1]-B[1])*(A[1]-B[1])
                                        + (A[2]-B[2])*(A[2]-B[2]));
                if (d < lim[a]) lim[a] = d;
                if (d < lim[b]) lim[b] = d;
                nb[a].push_back(b); nb[b].push_back(a);
            }

        // SMOOTH BOTH THE DIRECTION AND THE DISTANCE.
        //
        // A chunk is a bucket of triangles out of a fine mesh, so its normal
        // field is noisy and its edge lengths vary house to house. Offsetting
        // straight off that noise either inverts the surface or, once the
        // inversion is bounded away, leaves a piece too thin to read as flesh.
        // Averaging both fields over the one-ring a few times buys real
        // thickness at the same inversion budget: the sheet moves back as a
        // sheet instead of as several thousand independent decisions.
        for (int pass = 0; pass < 4; ++pass) {
            std::vector<float> sn(std::size_t(nV) * 3), sl(nV);
            for (std::uint32_t v = 0; v < nV; ++v) {
                float a[3] = { nrm[std::size_t(v)*3], nrm[std::size_t(v)*3+1], nrm[std::size_t(v)*3+2] };
                float d = lim[v]; int c = 1;
                for (std::uint16_t u : nb[v]) {
                    a[0] += nrm[std::size_t(u)*3]; a[1] += nrm[std::size_t(u)*3+1]; a[2] += nrm[std::size_t(u)*3+2];
                    d += lim[u]; ++c;
                }
                const float L = std::sqrt(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]);
                if (L > 1e-9f) { a[0] /= L; a[1] /= L; a[2] /= L; }
                else { a[0] = a[1] = a[2] = 0.0f; }
                sn[std::size_t(v)*3] = a[0]; sn[std::size_t(v)*3+1] = a[1]; sn[std::size_t(v)*3+2] = a[2];
                sl[v] = d / float(c);
            }
            nrm.swap(sn); lim.swap(sl);
        }

        Shape in;
        in.name = src.name + "s";            // "s" for solid
        in.desc = src.desc; in.vsize = src.vsize;
        in.skin = false;                     // meat is its own material
        in.layer = src.layer;
        in.tex = { g_goreD, g_goreN };
        in.vdata = src.vdata;                // every record copied whole:
        // AS DEEP AS THE GEOMETRY ALLOWS, ONE SAFE STEP AT A TIME.
        //
        // A fixed offset cannot work at either end. Big enough to read as a
        // chunk of a body, it turns the surface inside out -- 75% of triangles
        // flipped, measured. Small enough never to flip, it leaves a piece
        // 0.8 units thick across twenty, which is a closed solid and still
        // reads as a sheet of paper, because that is what a 25:1 slab is.
        //
        // So the sheet is walked inward in small steps, and a vertex takes a
        // step only if every triangle it belongs to survives it: still facing
        // the way it started, still with area. Flat, open regions travel the
        // whole budget; a tight fold stops where it must, on its own, without
        // anything having to be assumed about how tight folds get. The budget
        // is half a lattice cell, because a piece has no business being
        // thicker than the volume it was cut out of.
        std::vector<std::vector<std::uint32_t>> inc(nV);
        std::vector<float> fn0(std::size_t(nT) * 3, 0.0f);
        for (std::uint32_t f = 0; f < nT; ++f) {
            const std::uint16_t a = src.tris[f*3], b = src.tris[f*3+1], c = src.tris[f*3+2];
            if (a >= nV || b >= nV || c >= nV) continue;
            inc[a].push_back(f); inc[b].push_back(f); inc[c].push_back(f);
            const float* A = &pos[std::size_t(a)*3];
            const float* B = &pos[std::size_t(b)*3];
            const float* C = &pos[std::size_t(c)*3];
            const float u[3] = { B[0]-A[0], B[1]-A[1], B[2]-A[2] };
            const float w[3] = { C[0]-A[0], C[1]-A[1], C[2]-A[2] };
            float n[3] = { u[1]*w[2]-u[2]*w[1], u[2]*w[0]-u[0]*w[2], u[0]*w[1]-u[1]*w[0] };
            const float L = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
            if (L > 1e-12f) { n[0] /= L; n[1] /= L; n[2] /= L; }
            fn0[std::size_t(f)*3] = n[0]; fn0[std::size_t(f)*3+1] = n[1]; fn0[std::size_t(f)*3+2] = n[2];
        }

        float budget = 0.5f * g_cell;
        if (budget > t) budget = t;
        std::vector<float> cur(pos);
        const int steps = 24;
        const float dstep = budget / float(steps);
        auto safe = [&](std::uint32_t v, const float q[3]) {
            for (std::uint32_t f : inc[v]) {
                const std::uint16_t idx[3] = { src.tris[f*3], src.tris[f*3+1], src.tris[f*3+2] };
                const float* P[3];
                for (int k = 0; k < 3; ++k)
                    P[k] = (idx[k] == v) ? q : &cur[std::size_t(idx[k])*3];
                const float u[3] = { P[1][0]-P[0][0], P[1][1]-P[0][1], P[1][2]-P[0][2] };
                const float w[3] = { P[2][0]-P[0][0], P[2][1]-P[0][1], P[2][2]-P[0][2] };
                const float n[3] = { u[1]*w[2]-u[2]*w[1], u[2]*w[0]-u[0]*w[2], u[0]*w[1]-u[1]*w[0] };
                const float L = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
                if (L < 1e-9f) return false;
                const float* m = &fn0[std::size_t(f)*3];
                if ((n[0]*m[0] + n[1]*m[1] + n[2]*m[2]) / L < kSolidKeep) return false;
            }
            return true;
        };
        // A vertex that has been refused twice running is wedged: its
        // neighbours would have to move first, and in a fold they never do.
        // Retesting it on every remaining step is most of the cost of this
        // loop and buys nothing.
        std::vector<std::vector<std::uint32_t>> members(nW);
        for (std::uint32_t v = 0; v < nV; ++v) members[wid[v]].push_back(v);
        std::vector<std::uint8_t> stuck(nW, 0);
        for (int st = 0; st < steps; ++st)
            for (std::uint32_t g = 0; g < nW; ++g) {
                if (stuck[g] >= 2 || members[g].empty()) continue;
                const std::uint32_t v0 = members[g][0];
                const float* n = &nrm[std::size_t(v0)*3];
                if (n[0] == 0.0f && n[1] == 0.0f && n[2] == 0.0f) { stuck[g] = 2; continue; }
                const float* p = &cur[std::size_t(v0)*3];
                const float q[3] = { p[0] - n[0]*dstep, p[1] - n[1]*dstep, p[2] - n[2]*dstep };
                bool ok = true;
                for (std::uint32_t v : members[g]) if (!safe(v, q)) { ok = false; break; }
                if (!ok) { ++stuck[g]; continue; }
                stuck[g] = 0;
                for (std::uint32_t v : members[g]) {
                    cur[std::size_t(v)*3] = q[0];
                    cur[std::size_t(v)*3+1] = q[1];
                    cur[std::size_t(v)*3+2] = q[2];
                }
            }
        for (std::uint32_t v = 0; v < nV; ++v)   // only the position moves
            std::memcpy(in.vdata.data() + std::size_t(v) * src.vsize, &cur[std::size_t(v)*3], 12);
        in.tris.reserve(src.tris.size());
        for (std::uint32_t f = 0; f < nT; ++f) {   // wound to face inward
            in.tris.push_back(src.tris[f*3+2]);
            in.tris.push_back(src.tris[f*3+1]);
            in.tris.push_back(src.tris[f*3]);
        }

        // THE WALL BAND, AND WHY IT GETS ITS OWN VERTICES.
        //
        // An edge used by exactly one triangle is where the cut went through,
        // and that is where the two surfaces have to be joined or the piece is
        // a hollow bag again.
        //
        // The first build stitched the band out of the vertices either side of
        // it, which closed the geometry and produced garbage: an outer vertex
        // and its inner twin are the SAME record, so they carry the SAME UV,
        // so every band quad had exactly ZERO area in texture space. Measured
        // on the game's own output: 100% of band triangles, UV area 0.000e+00.
        // A quad with no UV extent does not sample a texture, it smears one
        // pixel across itself -- which is the ring of red and white stripes
        // that showed up on the small pieces.
        //
        // So the band is its own shape with its own vertices and a UV built
        // from real distance: across the wall, how tall the wall actually is;
        // along it, how long the edge actually is. Same units-per-tile as
        // everything else, so a band reads as flesh at the same scale whatever
        // size the piece is. Its own shape also means its own u16 index space,
        // so a piece with thousands of open edges cannot run out of room and
        // silently leave the hole it was supposed to close.
        struct Edge { int cnt = 0; std::uint16_t a = 0, b = 0, opp = 0; };
        std::unordered_map<std::uint64_t, Edge> edge;
        edge.reserve(std::size_t(nT) * 6);
        for (std::uint32_t f = 0; f < nT; ++f)
            for (int k = 0; k < 3; ++k) {
                const std::uint16_t ia = src.tris[f*3 + k], ib = src.tris[f*3 + (k+1)%3];
                const std::uint16_t ic = src.tris[f*3 + (k+2)%3];
                if (ia >= nV || ib >= nV || ic >= nV) continue;
                std::uint32_t wa = wid[ia], wb = wid[ib];
                if (wa == wb) continue;
                if (wa > wb) std::swap(wa, wb);
                Edge& e = edge[(std::uint64_t(wa) << 32) | wb];
                ++e.cnt; e.a = ia; e.b = ib; e.opp = ic;
            }
        // The inner sheet is MEAT: gore diffuse, Default shader, and now the
        // normals that shader has always needed. This shell's sheet and
        // band(s) gather in `mine` and are counted against the ceiling before
        // any of them joins `add`.
        std::vector<Shape> mine;
        ToMeat(in);
        if (!in.tris.empty()) mine.push_back(std::move(in));

        const std::uint32_t uvo = UVOff(src.desc);
        int bandNo = 0;
        Shape bd;
        auto freshBand = [&]() {
            char nm[16]; std::snprintf(nm, sizeof(nm), "%sb%d", src.name.c_str(), bandNo++);
            bd = Shape();
            bd.name = nm; bd.desc = src.desc; bd.vsize = src.vsize;
            bd.skin = false; bd.layer = src.layer;
            bd.tex = { g_goreD, g_goreN };
        };
        freshBand();
        auto put = [&](std::uint16_t srcV, const float p[3], float u, float v) {
            const std::uint8_t* rec = src.vdata.data() + std::size_t(srcV) * src.vsize;
            const std::size_t at = bd.vdata.size();
            bd.vdata.insert(bd.vdata.end(), rec, rec + src.vsize);
            std::memcpy(bd.vdata.data() + at, p, 12);
            if (uvo + 4 <= src.vsize) {
                const std::uint16_t uv[2] = { HalfOf(u), HalfOf(v) };
                std::memcpy(bd.vdata.data() + at + uvo, uv, 4);
            }
            return std::uint16_t(at / src.vsize);
        };
        for (const auto& [key, ed] : edge) {
            // AN ODD NUMBER OF TRIANGLES, NOT EXACTLY ONE. A body patch welded
            // by position is not always a clean two-manifold -- separate parts
            // of their surface touch, and an edge can come out used three times.
            // Those edges are boundaries just as surely as the ones used once,
            // and skipping them left a hole: measured, 180 of 610 pieces still
            // leaking after the seams were dealt with.
            if (!(ed.cnt & 1)) continue;
            const std::uint16_t a = ed.a, b = ed.b;
            if (a >= nV || b >= nV) continue;
            if (bd.vdata.size() / src.vsize > 65000) {
                if (!bd.tris.empty()) { ToMeat(bd); mine.push_back(std::move(bd)); }
                freshBand();
            }
            const float* oA = &pos[std::size_t(a)*3];
            const float* oB = &pos[std::size_t(b)*3];
            const float* iA = &cur[std::size_t(a)*3];
            const float* iB = &cur[std::size_t(b)*3];
            const float L = std::sqrt((oA[0]-oB[0])*(oA[0]-oB[0]) + (oA[1]-oB[1])*(oA[1]-oB[1])
                                    + (oA[2]-oB[2])*(oA[2]-oB[2])) / kGoreTile;
            const float hA = std::sqrt((oA[0]-iA[0])*(oA[0]-iA[0]) + (oA[1]-iA[1])*(oA[1]-iA[1])
                                     + (oA[2]-iA[2])*(oA[2]-iA[2])) / kGoreTile;
            const float hB = std::sqrt((oB[0]-iB[0])*(oB[0]-iB[0]) + (oB[1]-iB[1])*(oB[1]-iB[1])
                                     + (oB[2]-iB[2])*(oB[2]-iB[2])) / kGoreTile;
            // A deterministic per-edge shift so a hundred quads do not all show
            // the same corner of the texture. Derived from the edge itself, so
            // the same cut always looks the same.
            const float su = float((a * 7u + b * 13u) % 64u) / 64.0f;
            const float sv = float((a * 11u + b * 5u) % 64u) / 64.0f;
            // WOUND ONCE, AND WOUND BY TOPOLOGY.
            //
            // It used to be emitted twice, both windings, so it would show
            // whichever side you looked from. Two coincident opposite faces
            // enclose nothing and have no consistent orientation, and the
            // piece stops being a solid: measured on the game's own output,
            // the skin, its twin and their band together came to 429-1793
            // unpaired edges. Once the meat carries real normals there is
            // nothing to hide from, so the wall is one surface.
            //
            // Which way it faces follows from the mesh. The one triangle
            // that owns this boundary edge traverses it a->b; the outer sheet
            // keeps that winding and the inner sheet is its reverse, so a wall
            // that runs a->b along the outside and back b->a along the inside
            // continues both without contradicting either. Deciding it
            // geometrically instead -- turning each quad away from the corner
            // opposite it -- left 180 of 610 pieces leaking, because
            // neighbouring quads disagreed wherever the surface curved.
            const std::uint16_t q[4] = {
                put(a, oA, su,     sv),
                put(b, oB, su + L, sv),
                put(b, iB, su + L, sv + hB),
                put(a, iA, su,     sv + hA),
            };
            bd.tris.push_back(q[0]); bd.tris.push_back(q[2]); bd.tris.push_back(q[1]);
            bd.tris.push_back(q[0]); bd.tris.push_back(q[3]); bd.tris.push_back(q[2]);
        }
        if (!bd.tris.empty()) { ToMeat(bd); mine.push_back(std::move(bd)); }
        // COUNTED. If this shell's sheet and band(s) would put
        // the piece over the ceiling, it and every smaller shell after it stay
        // one-sided; Build() would otherwise refuse the whole piece.
        if (!src.skin && shapes.size() + add.size() + mine.size() > kShapeCeiling) break;
        for (Shape& s : mine) add.push_back(std::move(s));
    }
    for (Shape& s : add) shapes.push_back(std::move(s));
}

std::vector<std::uint8_t> Build(const Chunk& c, float* massOut)
{
    std::vector<Shape> shapes = c.shapes;
    // Reset first, so a piece that is refused reports nothing rather than the
    // piece built before it, and so the dedup below is counted.
    g_lastBuild = BuildStat{};
    // THE DOUBLED WIG (FT col 5). KS hairs come as two headparts, X and XHL,
    // with the same mesh and textures; the game draws them twice with
    // different alpha. Without that alpha two identical opaque surfaces
    // z-fight. An accessory shape identical in every byte the writer uses to an
    // earlier accessory in this piece is dropped. Only accessories are
    // compared: worn gear on layer 4 that draws one mesh twice is left alone.
    if (g_faceDedup) {
        std::vector<Shape> kept;
        kept.reserve(shapes.size());
        for (Shape& s : shapes) {
            bool dup = false;
            if (s.accessory)
                for (const Shape& k : kept) {
                    if (!k.accessory) continue;
                    if (k.desc != s.desc || k.vsize != s.vsize || k.feature != s.feature
                        || k.hasMatTint != s.hasMatTint || k.skin != s.skin || k.face != s.face
                        || k.layer != s.layer || k.solid != s.solid || k.blood != s.blood) continue;
                    if (s.hasMatTint && (k.matTint[0] != s.matTint[0] || k.matTint[1] != s.matTint[1]
                                         || k.matTint[2] != s.matTint[2])) continue;
                    if (k.vdata != s.vdata || k.tris != s.tris || k.tex != s.tex || k.liveTex != s.liveTex) continue;
                    dup = true;
                    break;
                }
            if (dup) { ++g_lastBuild.dedup; continue; }
            kept.push_back(std::move(s));
        }
        shapes.swap(kept);
    }
    Solidify(shapes, c.rindWorn);
    // NORMALS ON ACCESSORIES (FT col 4). Their records carry position and UV
    // only, and the lighting shaders an unskinned shape can take read a normal
    // and a bitangent, so hair, brows and eyes were lit from data they do not
    // have. ToMeat gives them the meat format every flesh shell already ships
    // with, its frame built from their own triangles and UVs.
    if (g_faceNormals)
        for (Shape& s : shapes)
            if (s.accessory && !(s.desc & (std::uint64_t(1) << 47)) && UVOff(s.desc) != 8) {
                const std::uint64_t before = s.desc;
                ToMeat(s);
                if (s.desc != before) ++g_lastBuild.normals;
            }
    // Bloody() is withdrawn: the blood is VANILLA -- the engine's
    // own spray and decals, which the landing impact now provides -- not a
    // painted shell. The machinery stays above; nothing calls it.
    const std::size_t nShapes = shapes.size();
    // A chunk carries THREE shapes per source patch -- the skin, the
    // inner sheet and the wall band -- and a
    // heavily dressed actor can put several layer-0 sources in one piece. A
    // ceiling of 24 would refuse whole chunks at
    // eight sources, so this one sits far above that, and the refusal is not
    // silent.
    // (g_lastBuild was reset at the top, before the first refusal.)
    ++g_uniqSeq;
    if (!nShapes) { g_lastBuild.why = "it holds no shapes"; return {}; }
    // A SEVERED LIMB IS NOT A SHARD. A shard is a handful of cells and a
    // dozen shapes; a severed body half is a hundred and thirty cells whose
    // fill will not fit in one sixteen-bit index list and arrives already
    // split across several shapes, each of which Solidify may then triple.
    // Measured on the real body, the worst cut seen is a sagittal bisection at
    // twenty-odd shapes -- so the ceiling is where an absurd chunk is still
    // refused and a real one never is.
    if (nShapes > kShapeCeiling) { g_lastBuild.why = "more shapes than the ceiling"; return {}; }
    for (const Shape& s : shapes)
        if (!s.vsize || s.vdata.size() % s.vsize) { g_lastBuild.why = "a shape whose records do not divide by its stride"; return {}; }

    // ---- centroid and bounds, in the body's bind space -------------------
    double sx = 0, sy = 0, sz = 0; std::uint64_t nPts = 0;
    float xa=1e30f, xb=-1e30f, ya=1e30f, yb=-1e30f, za=1e30f, zb=-1e30f;
    for (const Shape& s : shapes) {
        const std::size_t nV = s.vdata.size() / s.vsize;
        for (std::size_t i = 0; i < nV; ++i) {
            float p[3];
            PosOf(s.vdata.data() + i * s.vsize, s.desc, p);
            sx += p[0]; sy += p[1]; sz += p[2]; ++nPts;
            if (p[0]<xa) xa=p[0];
            if (p[0]>xb) xb=p[0];
            if (p[1]<ya) ya=p[1];
            if (p[1]>yb) yb=p[1];
            if (p[2]<za) za=p[2];
            if (p[2]>zb) zb=p[2];
        }
    }
    if (!nPts) { g_lastBuild.why = "it holds no vertices"; return {}; }
    const float C[3] = { float(sx/nPts), float(sy/nPts), float(sz/nPts) };
    const float hx = xb-xa, hy = yb-ya, hz = zb-za;
    // A chunk thinner than a twentieth of a unit in any axis is a sliver with
    // no volume to give physics, and one over five hundred units across is not
    // a chunk of anybody. Both are refused rather than shipped.
    if (!(hx > 0.05f && hy > 0.05f && hz > 0.05f)) { g_lastBuild.why = "thinner than a twentieth of a unit (a sliver)"; return {}; }
    if (hx > 500 || hy > 500 || hz > 500) { g_lastBuild.why = "more than 500 units across"; return {}; }
    const float rad = 0.5f * std::sqrt(hx*hx + hy*hy + hz*hz);

    // ---- principal axes, for a hull that is not mostly air ---------------
    double cov[3][3] = {}, E[3][3];
    for (const Shape& s : shapes) {
        const std::size_t nV = s.vdata.size() / s.vsize;
        for (std::size_t i = 0; i < nV; ++i) {
            float p[3];
            PosOf(s.vdata.data() + i * s.vsize, s.desc, p);
            const double d[3] = { p[0]-C[0], p[1]-C[1], p[2]-C[2] };
            for (int a = 0; a < 3; ++a) for (int b = 0; b < 3; ++b) cov[a][b] += d[a]*d[b];
        }
    }
    Jacobi3(cov, E);
    float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};
    for (const Shape& s : shapes) {
        const std::size_t nV = s.vdata.size() / s.vsize;
        for (std::size_t i = 0; i < nV; ++i) {
            float p[3];
            PosOf(s.vdata.data() + i * s.vsize, s.desc, p);
            const float d[3] = { p[0]-C[0], p[1]-C[1], p[2]-C[2] };
            for (int a = 0; a < 3; ++a) {
                const float t = float(d[0]*E[0][a] + d[1]*E[1][a] + d[2]*E[2][a]);
                if (t < lo[a]) lo[a] = t;
                if (t > hi[a]) hi[a] = t;
            }
        }
    }
    constexpr float kHavok = 69.9904f;
    // ---- the collision's reach, for the placer's floor rule ---------------
    // The eight corners of the box the hull block below writes, corner for
    // corner, in game units. The rigid body sits at the root with no offset
    // (kTplRigidBody's translation is zero and its rotation identity), so these
    // ARE the collision in the piece's own frame.
    for (int i = 0; i < 8; ++i) {
        const float t0 = (i&1) ? hi[0] : lo[0];
        const float t1 = (i&2) ? hi[1] : lo[1];
        const float t2 = (i&4) ? hi[2] : lo[2];
        const float cx = float(t0*E[0][0] + t1*E[0][1] + t2*E[0][2]);
        const float cy = float(t0*E[1][0] + t1*E[1][1] + t2*E[1][2]);
        const float cz = float(t0*E[2][0] + t1*E[2][1] + t2*E[2][2]);
        g_lastBuild.hullZH.push_back(cz);
        g_lastBuild.hullZH.push_back(std::sqrt(cx*cx + cy*cy));
    }
    {
        float hullRad0 = 0.0f;
        std::memcpy(&hullRad0, kTplHullHead + 4, 4);
        g_lastBuild.hullRadius = hullRad0 * kHavok;
    }

    // ---- mass from the chunk's own volume --------------------------------
    // Divergence theorem over the triangles. Exact for a closed mesh, and the
    // shell was just closed, so it is close here too; the oriented box volume
    // is the sanity bound, and when the mesh volume falls outside it the box
    // half-volume is used instead.
    double svol = 0;
    for (const Shape& s : shapes) {
        // The splatter shell is an OPEN sheet floating off the skin: its
        // signed-volume contribution is not volume, it is error. Blood
        // weighs nothing here.
        if (s.blood) continue;
        const std::size_t nT = s.tris.size() / 3;
        for (std::size_t t = 0; t < nT; ++t) {
            // v0/v1/v2, not a/b/c: `c` here shadowed the Chunk& parameter
            // this whole function is about.
            float v0[3], v1[3], v2[3];
            PosOf(s.vdata.data() + std::size_t(s.tris[t*3  ]) * s.vsize, s.desc, v0);
            PosOf(s.vdata.data() + std::size_t(s.tris[t*3+1]) * s.vsize, s.desc, v1);
            PosOf(s.vdata.data() + std::size_t(s.tris[t*3+2]) * s.vsize, s.desc, v2);
            const double ax=v0[0]-C[0], ay=v0[1]-C[1], az=v0[2]-C[2];
            const double bx=v1[0]-C[0], by=v1[1]-C[1], bz=v1[2]-C[2];
            const double cx=v2[0]-C[0], cy=v2[1]-C[1], cz=v2[2]-C[2];
            svol += (ax*(by*cz - bz*cy) - ay*(bx*cz - bz*cx) + az*(bx*cy - by*cx)) / 6.0;
        }
    }
    const double h3 = double(kHavok)*kHavok*kHavok;
    const double meshVol = std::fabs(svol) / h3;
    const double boxVol = double(hi[0]-lo[0]) * (hi[1]-lo[1]) * (hi[2]-lo[2]) / h3;
    double useVol = meshVol;
    if (!(useVol > 0.05 * boxVol) || !(useVol < 1.5 * boxVol)) useVol = boxVol * 0.5;
    // Density anchor: the shipping limb prop weighs 20 at 0.0047763 havok^3.
    float mass = float(20.0 * (useVol / 0.0047763));
    if (mass < 1.0f) mass = 1.0f;
    if (mass > 300.0f) mass = 300.0f;
    // A SHARD IS A HANDFUL OF FLESH AND MUST WEIGH LIKE ONE.
    //
    // The shipped meshes were coming out at thirteen to fifty units of mass --
    // heavier than the ragdoll's individual bones -- because the scale is taken
    // from DF's whole limb, where twenty is right. A fifty-unit lump appearing
    // inside a corpse does not get nudged out of it; it throws the corpse.
    // Severed limbs keep the real number, because a limb IS that heavy and
    // arrives alone. Debris is capped, and the cap is a physical claim rather
    // than a tuning knob: a piece you could hold in one hand.
    if (g_debris && mass > 4.0f) mass = 4.0f;
    if (massOut) *massOut = mass;
    const float rscale = (rad / 10.016f) * (rad / 10.016f);   // template bound radius

    // ---- tables ----------------------------------------------------------
    std::vector<std::string> strs = { "FleshChunk", "BSX", "Root" };
    for (const Shape& s : shapes) strs.push_back(s.name);

    static const char* kTypes[] = {
        "BSFadeNode", "BSXFlags", "bhkConvexVerticesShape", "bhkRigidBody",
        "bhkCollisionObject", "NiNode", "BSTriShape", "BSDismemberSkinInstance",
        "NiSkinData", "NiSkinPartition", "BSLightingShaderProperty",
        "BSShaderTextureSet", "NiAlphaProperty",
    };
    enum { tFade, tBSX, tHull, tRigid, tColl, tNode, tTri, tDSI, tSkinD, tSkinP, tShader, tTexSet, tAlpha };

    bool anyBlood = false;
    for (const Shape& sh : shapes) if (sh.blood) anyBlood = true;
    // PER-SHAPE SKELETON (cfg D col 5 = 1). Only shapes that go onto the
    // game's skin-tint (type-5) or FaceGen (type-4) block -- or whose vertex
    // record cannot be stripped -- keep the 6-block skinned form, because
    // their live body and head draw skinned on those shader types. Meat, bone,
    // Solidify sheets and bands, hair, accessories, worn gear and S 0 shapes
    // drop the skeleton (3 blocks, inline geometry rebased onto C) inside the
    // same NIF. D col 5 = 0 keeps every shape skinned as a one-line retreat.
    const bool whyLog = getenv("FC_WHY") != nullptr;
    std::vector<int> shapeRigid(nShapes, 0);
    std::vector<int> shapeBase(nShapes, 0);
    int nextBlock = 6;
    bool allRigid = (g_rigid != 0) && (nShapes > 0);
    for (std::size_t s = 0; s < nShapes; ++s) {
        const Shape& sh = shapes[s];
        const bool stripOk = (g_rigid != 0) && Strippable(sh.desc, sh.vsize);
        if (g_rigid != 0 && !stripOk && whyLog)
            std::fprintf(stderr, "  [rigid off] shape '%s' desc=0x%016llX vsize=%u skinOff=%u\n",
                         sh.name.c_str(), (unsigned long long)sh.desc, sh.vsize, SkinOff(sh.desc));
        const bool haveSkinTex = sh.tex.size() > 7 && !sh.tex[2].empty() && !sh.tex[7].empty();
        const bool wantFaceGen = (g_faceMaps == 1) && sh.face && FaceGenTexOK(sh.liveTex);
        const bool wantSkinBlk = sh.skin && haveSkinTex && (g_skinShader == 1) && g_haveTint && !wantFaceGen;
        const bool sRigid      = stripOk && !wantFaceGen && !wantSkinBlk;
        shapeRigid[s] = sRigid ? 1 : 0;
        if (!sRigid) allRigid = false;
        shapeBase[s] = nextBlock;
        nextBlock += sRigid ? 3 : 6;
    }
    g_lastBuild.rigid  = allRigid;
    g_lastBuild.shapes = int(nShapes);
    // THE ALPHA BLOCKS: one per distinct (flags, threshold) pair, after every
    // shape's blocks. The blood shell's pair comes first, as its single block
    // always did; with no blood and no cut-out shape there are none, and the
    // file is the one it always was.
    //
    // A CUT-OUT ACCESSORY (FT col 3 = 1): a feature-6 accessory (hair, brows)
    // gets flags 0x12EC -- alpha TEST only, function GREATER, no blend -- at
    // threshold 128, the word and value vanilla hair and mouths carry on disk.
    // A test writes depth and has no draw-order problem on a piece.
    const int alphaBase = nextBlock;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> alphaPairs;
    std::vector<int> alphaOf(nShapes, -1);
    auto alphaSlot = [&](std::uint16_t fl, std::uint8_t thr) -> int {
        for (std::size_t i = 0; i < alphaPairs.size(); ++i)
            if (alphaPairs[i].first == fl && alphaPairs[i].second == thr) return alphaBase + int(i);
        alphaPairs.emplace_back(fl, thr);
        return alphaBase + int(alphaPairs.size()) - 1;
    };
    if (anyBlood)
        for (std::size_t s = 0; s < nShapes; ++s)
            if (shapes[s].blood) alphaOf[s] = alphaSlot(0x12EC, 40);
    if (g_faceCutout == 1)
        for (std::size_t s = 0; s < nShapes; ++s)
            if (!shapes[s].blood && shapes[s].accessory && shapes[s].feature == int(6)) {
                alphaOf[s] = alphaSlot(0x12EC, 128);
                ++g_lastBuild.cutout;
            }
    const int nBlocks = alphaBase + int(alphaPairs.size());
    std::vector<std::uint16_t> tidx(nBlocks);
    tidx[0]=tFade; tidx[1]=tBSX; tidx[2]=tHull; tidx[3]=tRigid; tidx[4]=tColl; tidx[5]=tNode;
    for (std::size_t s = 0; s < nShapes; ++s) {
        const int b = shapeBase[s];
        tidx[b] = tTri;
        if (shapeRigid[s]) { tidx[b+1]=tShader; tidx[b+2]=tTexSet; }
        else { tidx[b+1]=tDSI; tidx[b+2]=tSkinD; tidx[b+3]=tSkinP; tidx[b+4]=tShader; tidx[b+5]=tTexSet; }
    }
    std::vector<std::vector<std::uint8_t>> blocks(nBlocks);
    for (std::size_t i = 0; i < alphaPairs.size(); ++i) {
        // Measured off a shipping stump mesh, block 25 (the blood pair):
        // name -1, extra 0, controller -1, flags u16, threshold u8. 0x12EC
        // is alpha TEST only (blend bit 0 clear), function GREATER.
        tidx[alphaBase + int(i)] = tAlpha;
        W w; w.i32(-1); w.u32(0); w.i32(-1); w.u16(alphaPairs[i].first); w.u8(alphaPairs[i].second);
        blocks[alphaBase + int(i)] = std::move(w.b);
    }

    {   // BSFadeNode root
        W w;
        w.i32(0); w.u32(1); w.i32(1); w.i32(-1);
        w.avxform();
        w.i32(4);
        w.u32(1 + std::uint32_t(nShapes));
        w.i32(5);
        for (std::size_t s = 0; s < nShapes; ++s) w.i32(shapeBase[s]);
        w.u32(0);
        blocks[0] = std::move(w.b);
    }
    {   // BSXFlags 198 = Havok|Ragdoll|Dynamic|Articulated, as the prop ships
        W w; w.i32(1); w.u32(198); blocks[1] = std::move(w.b);
    }
    {   // bhkConvexVerticesShape: template head, then the oriented box.
        // Plane convention, measured off the template:
        // n . x + d = 0, with n pointing OUT of the solid.
        W w;
        w.raw(kTplHullHead, sizeof(kTplHullHead));
        w.u32(8);
        for (int i = 0; i < 8; ++i) {
            const float t0 = (i&1) ? hi[0] : lo[0];
            const float t1 = (i&2) ? hi[1] : lo[1];
            const float t2 = (i&4) ? hi[2] : lo[2];
            w.f32(float(t0*E[0][0] + t1*E[0][1] + t2*E[0][2]) / kHavok);
            w.f32(float(t0*E[1][0] + t1*E[1][1] + t2*E[1][2]) / kHavok);
            w.f32(float(t0*E[2][0] + t1*E[2][1] + t2*E[2][2]) / kHavok);
            w.f32(0);
        }
        w.u32(6);
        for (int a = 0; a < 3; ++a)
            for (int sgn = 0; sgn < 2; ++sgn) {
                const float s2 = sgn ? 1.0f : -1.0f;
                w.f32(s2*float(E[0][a])); w.f32(s2*float(E[1][a])); w.f32(s2*float(E[2][a]));
                w.f32((sgn ? -hi[a] : lo[a]) / kHavok);
            }
        blocks[2] = std::move(w.b);
    }
    {   // bhkRigidBody: shipping bytes, mass and inertia scaled to this chunk
        std::vector<std::uint8_t> rb(kTplRigidBody, kTplRigidBody + sizeof(kTplRigidBody));
        // ---- WHY A SHARD MUST NOT BE A CORPSE, PHYSICALLY -----------------
        //
        // The template is DF's limb body and it is set up to BE a limb: its
        // collision layer is 32, DEADBIP -- the same layer the ragdoll it just
        // came off is on -- and its Havok quality type is 4, MOVING, which is
        // continuous collision detection.
        //
        // Both are wrong for a shard, and together they are why a body kicks
        // across the room when its pieces appear. A shard is spawned AT the
        // bone it was cut from, which means its collision shape starts fully
        // inside the corpse's. Havok is then asked to resolve a deep
        // penetration between two dead bipeds with CCD switched on, several
        // times over in the same frame, and it does so the only way it can:
        // by shoving them apart hard. The corpse, being lighter, is the one thrown.
        //
        // BOTH get L_DEBRIS_SMALL. The first fix gave shards
        // layer 4, CLUTTER, and left severed sections on DEADBIP. Testing
        // showed pieces were still being shot out of NPCs, and the
        // reason is in Skyrim's own collision table: CLUTTER collides with
        // L_CHARCONTROLLER and DEADBIP collides with everything a corpse does,
        // so both were still biped fights. Read out of the 55 COLL records in
        // Skyrim.esm, the layer that collides with static geometry and the
        // ground and with nothing that walks is 19, L_DEBRIS_SMALL -- what
        // Bethesda uses for physics debris spawned on top of actors. Sections
        // take it from the template (blobs.h); shards take it here. Debris gets:
        //
        //   layer 19, L_DEBRIS_SMALL -- collides with the world, not with the
        //   target it just came off.
        //
        //   quality 3, DEBRIS -- Havok's own name for exactly this: small,
        //   cheap, allowed to tolerate penetration rather than be violently
        //   corrected out of it. Turning CCD off is the half that stops the
        //   kick; the layer is the half that stops it being a biped fight.
        //
        // Offsets are anchored: the filter's layer byte is at +4
        // of a bhkRigidBody, and the motion quartet at +224 is fixed by
        // maxAngularVelocity reading 31.57 at +216, which is the value the
        // format documents there and the same anchor blobs.h fingerprints.
        if (g_debris) {
            rb[4]   = 19;   // HavokFilter.layer  : L_DEBRIS_SMALL
            rb[227] = 3;    // qualityType        : DEBRIS
        }
        std::memcpy(rb.data() + 180, &mass, 4);
        for (int k : { 0, 5, 10 }) {
            float v; std::memcpy(&v, rb.data() + 116 + 4*k, 4);
            v *= (mass / 20.0f) * rscale;
            std::memcpy(rb.data() + 116 + 4*k, &v, 4);
        }
        blocks[3] = std::move(rb);
    }
    {   W w; w.i32(0); w.u16(0x81); w.i32(3); blocks[4] = std::move(w.b); }
    {   // NiNode "Root": the chunk's one and only bone
        W w; w.i32(2); w.u32(0); w.i32(-1); w.avxform(); w.i32(-1); w.u32(0); w.u32(0);
        blocks[5] = std::move(w.b);
    }

    for (std::size_t s = 0; s < nShapes; ++s) {
        const Shape& sh = shapes[s];
        const int b = shapeBase[s];
        const bool sRigid = shapeRigid[s] != 0;
        const std::uint32_t nV = std::uint32_t(sh.vdata.size() / sh.vsize);
        const std::uint32_t nT = std::uint32_t(sh.tris.size() / 3);
        if (!nV || !nT || nV > 0xFFFF || nT > 0xFFFF) { g_lastBuild.why = "a shape with no triangles, or past 65,535 vertices or triangles"; return {}; }
        const std::uint32_t so = SkinOff(sh.desc);
        if (so + 12 > sh.vsize) { g_lastBuild.why = "a shape whose skin block does not fit its records"; return {}; }

        // THE RECORDS, chosen per shape (`sRigid` above).
        //
        //   rigid (`sRigid`): the record loses its skin block and its POSITION
        //          is rebased onto the chunk's centroid, because there is no
        //          bone left to carry it there.
        //   skinned (`!sRigid`): the record is kept whole, re-skinned to bone 0
        //          at weight one, and the positions are untouched -- the single
        //          bone's own translation (-C) moves the shape onto the exact
        //          same origin as its rigid neighbours.
        // ---- THEIR COLOUR ---------------------------------------------------
        //
        //   The ordinary lighting shader (cfg S 0) multiplies the diffuse by
        //   the vertex colour on rigid skin shapes. Their tint goes into the
        //   lane as the multiplier that matches the skin shader's blend
        //   (SkinVertexColour).
        //
        //   The skin-tint block (cfg S 1) and FaceGen block (cfg FT col 1)
        //   keep their shapes skinned (`!sRigid` above), so they take the
        //   game's skinned technique-5 and technique-4 shaders directly and
        //   need no artificial vertex-colour lane.
        //
        // The vertex-colour lane is added only where all of these hold:
        //   * the config has not turned it off (a gain above zero).
        //   * THIS shape is rigid (`sRigid`) -- the colour then goes at the
        //     very end of the record, where the skinning bytes used to be, and
        //     NOTHING MOVES. On a skinned shape it is neither needed nor
        //     attempted.
        //   * their tint was actually read off their live shader.
        //   * this shape is their SKIN. Meat and bone are not skin-toned: the
        //     cut face is gore texture and stays as it is.
        //   * the source record has no colour lane of its own. A second one
        //     would leave four bytes that no channel owns; such a shape keeps
        //     the lane and the colours it came with.
        // and the new offset still fits a nibble, which is offset/4 <= 15.
        const bool haveSkinTex  = sh.tex.size() > 7 && !sh.tex[2].empty() && !sh.tex[7].empty();
        const bool tintShape    = g_vcTint && sRigid && g_haveTint && sh.skin
                                  && (sh.desc & (std::uint64_t(1) << 49)) == 0
                                  && (so + 4u) <= 60u;
        // No tint, no skin block: without one it would wear the template's
        // white. Under per-shape skinning any FaceGen or skin-block shape is
        // already `!sRigid`, so `faceLane` stays an unreachable guard.
        // THEIR OWN FACE ON THE FACEGEN BLOCK (FT col 1). A face whose live
        // texture list carries its detail map (3) and its FaceTint map (6)
        // takes the type-4 block the game draws that head with, written
        // skinned (`!sRigid` above) with no artificial vertex-colour lane.
        const bool faceLane     = g_vcTint && sRigid
                                  && (sh.desc & (std::uint64_t(1) << 49)) == 0
                                  && (so + 4u) <= 60u;
        const bool useFaceGen   = g_faceMaps == 1 && sh.face && FaceGenTexOK(sh.liveTex)
                                  && (!sRigid || faceLane);
        // HAIR AND BROWS ON THE HAIR-TINT BLOCK (FT col 2), in the colour read
        // off their live material. Technique 6 unskinned reads a normal and a
        // bitangent, so only a shape that has them (FT col 4) takes it.
        const bool hasNormals   = (sh.desc & (std::uint64_t(1) << 47)) != 0;
        const bool useHair      = g_faceHair >= 1 && sh.accessory && !sh.skin && sh.feature == 6
                                  && sh.hasMatTint && hasNormals;
        // FEATURE-5 ACCESSORIES (FT col 2 = 2): horns, frills and brows of an
        // Argonian or an Orc, on the skin-tint block in their own colour,
        // WITHOUT model space normals and without a lane (technique 5
        // unskinned non-MSN reads a normal and a bitangent: FT col 4 again).
        // One whose normal map is a _msn stays as it was.
        const bool accMsn       = sh.tex.size() > 1 && sh.tex[1].size() >= 8
                                  && EndsWithI(sh.tex[1], "_msn.dds");
        const bool useAccSkin   = g_faceHair >= 2 && sh.accessory && !sh.skin && sh.feature == 5
                                  && sh.hasMatTint && hasNormals && !accMsn
                                  && (sh.desc & (std::uint64_t(1) << 49)) == 0;
        const bool useSkinBlock = sh.skin && haveSkinTex && g_skinShader == 1
                                  && g_haveTint && (!sRigid || tintShape) && !useFaceGen;
        // ONE CONDITION FOR THE LANE. It sizes the record, declares the
        // channel, writes the bytes and sets the shader flag; a lane declared
        // and not written is a piece that never appears.
        const bool laneShape    = tintShape || (useFaceGen && sRigid);
        // On the ordinary shader a channel that asks for more than white is
        // cut off there, and the piece comes out darker than they are.
        const float vcol[3] = { SkinVertexColour(0) * g_tintGain,
                                SkinVertexColour(1) * g_tintGain,
                                SkinVertexColour(2) * g_tintGain };
        const bool clipped = tintShape && !useSkinBlock && !useFaceGen
                             && (OverWhite(vcol[0]) || OverWhite(vcol[1]) || OverWhite(vcol[2]));
        if (sh.skin)                   ++g_lastBuild.skinShapes;
        if (tintShape || useSkinBlock || useFaceGen) ++g_lastBuild.tinted;
        if (useSkinBlock)              ++g_lastBuild.skinBlock;
        if (clipped)                   ++g_lastBuild.clipped;
        if (useFaceGen)                ++g_lastBuild.faceGen;
        if (useHair)                   ++g_lastBuild.hairTint;
        if (useAccSkin)                ++g_lastBuild.accSkin;

        const std::uint32_t copyN = sRigid ? so : sh.vsize;
        const std::uint32_t vsz  = copyN + (laneShape ? 4u : 0u);
        std::uint64_t desc = sRigid ? RigidDesc(sh.desc) : sh.desc;
        if (laneShape) desc = WithColour(desc, copyN);
        // White beside the skin block, which applies their tint itself, and
        // beside the FaceGen block, whose colour is in its maps; the
        // matching multiplier on the ordinary lighting shader.
        const bool whiteLane = useSkinBlock || useFaceGen;
        const std::uint8_t col[4] = {
            whiteLane ? std::uint8_t(0xFF) : Byte255(vcol[0]),
            whiteLane ? std::uint8_t(0xFF) : Byte255(vcol[1]),
            whiteLane ? std::uint8_t(0xFF) : Byte255(vcol[2]),
            0xFF
        };
        std::vector<std::uint8_t> vd(std::size_t(nV) * vsz);
        for (std::uint32_t i = 0; i < nV; ++i) {
            const std::uint8_t* src = sh.vdata.data() + std::size_t(i) * sh.vsize;
            std::uint8_t* dst = vd.data() + std::size_t(i) * vsz;
            std::memcpy(dst, src, copyN);
            if (laneShape) std::memcpy(dst + copyN, col, 4);
            if (sRigid) {
                float p[3];
                PosOf(src, sh.desc, p);
                p[0] -= C[0]; p[1] -= C[1]; p[2] -= C[2];
                std::memcpy(dst, p, 12);
            } else {
                std::uint8_t* r = dst + so;
                r[0] = 0x00; r[1] = 0x3C;       // half 1.0
                std::memset(r + 2, 0, 6);       // remaining weights zero
                std::memset(r + 8, 0, 4);       // all four bone indices zero
            }
        }

        float pxa=1e30f,pxb=-1e30f,pya=1e30f,pyb=-1e30f,pza=1e30f,pzb=-1e30f;
        for (std::uint32_t i = 0; i < nV; ++i) {
            float p[3];
            PosOf(vd.data() + std::size_t(i) * vsz, desc, p);
            if (p[0]<pxa) pxa=p[0];
            if (p[0]>pxb) pxb=p[0];
            if (p[1]<pya) pya=p[1];
            if (p[1]>pyb) pyb=p[1];
            if (p[2]<pza) pza=p[2];
            if (p[2]>pzb) pzb=p[2];
        }
        const float bc[3] = { (pxa+pxb)*0.5f, (pya+pyb)*0.5f, (pza+pzb)*0.5f };
        const float br = 0.5f * std::sqrt((pxb-pxa)*(pxb-pxa) + (pyb-pya)*(pyb-pya) + (pzb-pza)*(pzb-pza));
        const int shaderBlk = sRigid ? (b + 1) : (b + 4);

        {   W w;
            w.i32(3 + int(s));
            w.u32(0); w.i32(-1);
            w.avxform(g_noDecals ? 0x400u : 0u);
            w.i32(-1);
            w.f32(bc[0]); w.f32(bc[1]); w.f32(bc[2]); w.f32(br);
            w.i32(sRigid ? -1 : (b + 1)); w.i32(shaderBlk); w.i32(alphaOf[s]);
            w.u64(desc);
            if (sRigid) w.b.reserve(w.b.size() + 8 + vd.size() + sh.tris.size() * 2 + 4);
            if (sRigid) {
                // numTriangles, numVertices, dataSize, then the geometry, then
                // particleDataSize. dataSize == nV*vertexSize + nT*6 -- measured
                // exact on three shipping unskinned meshes.
                w.u16(std::uint16_t(nT)); w.u16(std::uint16_t(nV));
                w.u32(std::uint32_t(vd.size()) + nT * 6u);
                w.raw(vd.data(), vd.size());
                w.raw(sh.tris.data(), sh.tris.size() * 2);
                w.u32(0);
            } else {
                w.u16(0); w.u16(0);      // skinned shapes carry no inline data
                w.u32(0); w.u32(0);
            }
            blocks[b] = std::move(w.b);
        }
        if (!sRigid) {
        {   W w;
            w.i32(b + 2); w.i32(b + 3); w.i32(0);
            w.u32(1); w.i32(5);
            w.u32(1); w.u16(257); w.u16(32);
            blocks[b + 1] = std::move(w.b);
        }
        {   // NiSkinData: identity at the root, and the one bone carrying
            // minus the chunk centroid -- this is what re-origins the piece.
            W w;
            w.ident9(); w.f32(0); w.f32(0); w.f32(0); w.f32(1);
            w.u32(1); w.u8(1);
            w.ident9(); w.f32(-C[0]); w.f32(-C[1]); w.f32(-C[2]); w.f32(1);
            w.f32(bc[0]-C[0]); w.f32(bc[1]-C[1]); w.f32(bc[2]-C[2]); w.f32(br);
            w.u16(std::uint16_t(nV));
            {   const std::size_t at = w.b.size();
                w.b.resize(at + 6 * std::size_t(nV));
                const float one = 1.0f;
                for (std::uint32_t i = 0; i < nV; ++i) {
                    const std::uint16_t x = std::uint16_t(i);
                    std::memcpy(w.b.data() + at + 6 * std::size_t(i), &x, 2);
                    std::memcpy(w.b.data() + at + 6 * std::size_t(i) + 2, &one, 4);
                } }
            blocks[b + 2] = std::move(w.b);
        }
        {   W w;
            w.u32(1);
            w.b.reserve(4 + 4 + 4 + 8 + vd.size() + 12 + 1 + 2 * std::size_t(nV) + 1 + 16 * std::size_t(nV) + 1
                        + sh.tris.size() * 2 + 1 + 4 * std::size_t(nV) + 2 + 8 + sh.tris.size() * 2);
            w.u32(std::uint32_t(vd.size()));
            w.u32(vsz);
            w.u64(desc);
            w.raw(vd.data(), vd.size());
            w.u16(std::uint16_t(nV)); w.u16(std::uint16_t(nT));
            w.u16(1); w.u16(0); w.u16(4);
            w.u16(0);
            w.u8(1);
            w.seq16(nV);
            w.u8(1);
            {   const float one[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
                w.rep(one, 16, nV); }
            w.u8(1);
            w.raw(sh.tris.data(), sh.tris.size() * 2);
            w.u8(1);
            {   const std::uint8_t z = 0;
                w.rep(&z, 1, std::size_t(nV) * 4); }
            w.u16(0);
            w.u64(desc);
            w.raw(sh.tris.data(), sh.tris.size() * 2);
            blocks[b + 3] = std::move(w.b);
        }
        }
        {   // Shader. The block used and the type stamped in it must match.
            // THE SKIN BLOCK IS USED ONLY WHEN THE CONFIG ASKS (cfg S 1),
            // AND IT CARRIES THEIR COLOUR WHEN ONE WAS READ.
            //
            // The 112-byte type-5 block ends in three floats -- their skin tint
            // -- and the 100-byte type-0 block does not have them at all. So
            // on the default block their colour has to arrive as a vertex
            // colour, and the skin block with no tint written would wear the
            // template's own (1,1,1) and come out as bleached meat, which is
            // why a body with no tint read never gets it.
            //
            // The block needs that number: with their
            // tint in hand the skin path is right and the piece matches them;
            // without it the skin path is guaranteed wrong and the ordinary
            // lighting shader is the right one. The config switch (S 1)
            // turns the block on for anyone who wants to test it.
            // THE SKIN BLOCK IS ONLY USED IF ITS TEXTURES ARE THERE.
            //
            // Type 5 with FaceGen_RGB_Tint and Soft_Lighting -- which is what
            // their own body mesh uses, read off the disk, and therefore what a
            // piece of them must use to look like them -- samples FOUR textures:
            // diffuse, model-space normal, the subsurface map at slot 2 and the
            // specular at slot 7. Handed an empty slot 2 it does not degrade
            // gracefully; it renders a flat pale blue wash, the normal map
            // showing through where the skin should be. That is the cyan, twice.
            //
            // ReadTextures rebuilds the missing pair from the diffuse and
            // checks the files open. When even that fails, this shape does not
            // get the skin block at all -- the ordinary lighting shader needs
            // only slots 0 and 1 and has always rendered these shapes correctly.
            // So the worst case is a piece that is their shape but not their colour,
            // and cyan is no longer reachable.
            // ON A PIECE THAT HAS NO SKELETON THE SKIN-TINT SHADER NEEDS A
            // VERTEX COLOUR.
            //
            // Their body's skin shape is TYPE 5 with flags1 82601303 -- and bit 1
            // of that is SLSF1_Skinned. A forged piece is RIGID: it has no skin
            // instance, no bone palette and no partition, and writing that bit
            // onto it is what originally stopped every piece from ever
            // appearing. So it must be cleared, and 82601301 is a skin shader
            // told its geometry is not skinned.
            //
            // The game has very few shaders for that. Read out of its shader
            // package: for unskinned geometry with model space normals, every
            // skin-tint vertex shader takes a vertex colour, and every pixel
            // shader that goes with them has soft lighting. A rigid piece on
            // this block with no colour lane asks for a shader that does not
            // exist, and renders a flat pale blue wash. With the colour flag
            // set and no lane behind it, the shader reads a colour out of a
            // buffer that has none, and renders flat cyan. No better data
            // cures either: the donor's flags, the default's flags, the
            // subsurface map moved to the slot a NIF means by it, or a texture
            // set matching their body mesh EXACTLY -- slots 0, 1, 2, 7 and
            // nothing else.
            //
            // So on a rigid shape the block is used only with a real colour
            // lane beside it (`tintShape`, above), filled with white, and it
            // keeps its soft lighting. It stays off unless the config asks for
            // it: the ordinary lighting shader has rendered these shapes
            // correctly in every build that used it.
            // FOUR BLOCKS, each a shipping block of the length its type
            // demands (blobs.h): the type-4 FaceGen head, the type-6 hair,
            // the type-5 skin, and the type-0 default.
            const bool skinTpl = useSkinBlock || useAccSkin;
            const unsigned char* tpl = useFaceGen ? kTplShaderFaceGen
                                     : useHair    ? kTplShaderHair
                                     : skinTpl    ? kTplShaderSkin : kTplShaderDefault;
            const std::size_t len    = useFaceGen ? sizeof(kTplShaderFaceGen)
                                     : useHair    ? sizeof(kTplShaderHair)
                                     : skinTpl    ? sizeof(kTplShaderSkin) : sizeof(kTplShaderDefault);
            std::vector<std::uint8_t> sp(tpl, tpl + len);
            // THE NEW BLOCKS CARRY NO COLOUR FLAG OF THEIR OWN: Vertex_Colors
            // is cleared here and set again below only where a lane was
            // written (or the source had one). The FaceGen template ships with
            // it set; the hair and the accessory skin block have no lane.
            // Vertex_Alpha (flags1 bit 3) goes with it.
            if (useFaceGen || useHair || useAccSkin) {
                std::uint32_t f1 = 0, f2 = 0;
                std::memcpy(&f1, sp.data() + 16, 4);
                std::memcpy(&f2, sp.data() + 20, 4);
                f1 &= ~0x8u;                     // SLSF1_Vertex_Alpha
                f2 &= ~0x20u;                    // SLSF2_Vertex_Colors
                if (useAccSkin) f1 &= ~(1u << 12);   // no Model_Space_Normals: their normal map is not a _msn
                std::memcpy(sp.data() + 16, &f1, 4);
                std::memcpy(sp.data() + 20, &f2, 4);
            }
            // A RIGID SHAPE MUST NOT DECLARE ITSELF SKINNED.
            //
            // This is what originally stopped every forged piece from
            // ever appearing. Both shader templates are shipping bytes lifted
            // out of Dismembering Framework's limb prop, which is a SKINNED
            // mesh -- so both carry SLSF1_Skinned, bit 1 of flags1, and every
            // skinned shape on this body carries it too (0x82601303,
            // 0x82401303, 0x82400303: all of them). Writing that shader onto a
            // BSTriShape whose skin reference is -1 tells the engine to set up
            // skinned rendering for geometry that has no skin instance, no
            // bone palette and no partition, and the shape simply never
            // builds. Silently: the reference exists, the file is on disk and
            // reopens, the watcher places it, and it never gets 3D. A test log
            // showed that forty times in a row.
            //
            // blobs.h warned about this class of mistake in its own header --
            // "the file will not load at all -- silently, with nothing spawned
            // and nothing logged" -- about the shader LENGTH. It is just as
            // true of the shader's flags.
            // ONE FLAG WAS WRONG, AND THE FIRST FIX THREW OUT TWO MORE WITH IT.
            //
            // kTplShaderSkin comes from Dismembering Framework's limb prop and
            // carries that mesh's flags. Exactly one of them is wrong for a
            // piece with no colour lane:
            //
            //   flags2 bit 5, SLSF2_Vertex_Colors. It tells the shader every
            //   vertex carries a colour. Neither source vertex format has a
            //   colour channel -- their skin is Vertex|UVs|Skinned and the meat
            //   is Vertex|UVs|Normals|Tangents|Skinned, checked in the
            //   descriptor -- so with the flag and no lane the shader read a
            //   per-vertex colour out of a buffer that has none and got flat,
            //   uniform cyan.
            //
            // The first fix took the DEFAULT block's flags
            // wholesale, which cured the cyan and also threw away the two
            // bits that are not wrong at all:
            //
            //   flags1 bit 21, SLSF1_FaceGen_RGB_Tint -- the flag that makes
            //   the shader APPLY the tint colour. Without it the three floats
            //   are still sitting in the block being ignored, as testing showed:
            //   pale shards off a purple target, no cyan
            //   and no colour either.
            //
            //   flags2 bit 25, SLSF2_Soft_Lighting -- subsurface softening,
            //   which is what skin wants, and on a rigid piece a bit the block
            //   cannot lose: the game has no skin-tint shader for it without.
            //
            // The bit list is anchored: bit 12 of flags1 is
            // Model_Space_Normals, which this file has relied on by name since
            // the meat format was worked out, and the same list gives bit 21.
            //
            // So the skin block keeps its OWN flags and clears one bit, which is
            // set again below wherever a colour lane was written.
            if (useSkinBlock) {
                std::uint32_t f2 = 0;
                std::memcpy(&f2, sp.data() + 20, 4);
                f2 &= ~0x20u;                    // SLSF2_Vertex_Colors
                std::memcpy(sp.data() + 20, &f2, 4);
            }
            if (sRigid) {
                std::uint32_t f1 = 0;
                std::memcpy(&f1, sp.data() + 16, 4);
                f1 &= ~2u;                       // SLSF1_Skinned
                std::memcpy(sp.data() + 16, &f1, 4);
            }
            // THE FLAG AND THE CHANNEL ARE SET IN THE SAME BREATH.
            //
            // SLSF2_Vertex_Colors on a buffer with no colour lane is what
            // turned every shard cyan at first, and the reverse -- a colour
            // lane no shader reads -- is four wasted bytes a vertex. So one
            // condition, `laneShape`, writes the lane and sets the flag, and a
            // shape that came with a lane of its own keeps both: a shape never
            // carries one without the other.
            if (laneShape || (desc & (std::uint64_t(1) << 49)) != 0) {
                std::uint32_t f2 = 0;
                std::memcpy(&f2, sp.data() + 20, 4);
                f2 |= 0x20u;                     // SLSF2_Vertex_Colors
                std::memcpy(sp.data() + 20, &f2, 4);
            }
            if (sh.skin && !useSkinBlock) {
                // Model space normals: bit 12 of flags1. The body's normal map
                // is a _msn, and that bit is the only thing the skin path was
                // giving it that the ordinary lighting shader does not.
                std::uint32_t f1 = 0;
                std::memcpy(&f1, sp.data() + 16, 4);
                f1 |= 1u << 12;
                std::memcpy(sp.data() + 16, &f1, 4);
            }
            // THEIR COLOUR, WRITTEN INTO THE PIECE.
            //
            // Offsets 100, 104 and 108 of the 112-byte skin block: the three
            // floats the type-0 block does not have. Measured off the shipping
            // template, where all three are 1.0: white skin.
            if (useSkinBlock && g_haveTint && sp.size() >= 112) {
                std::memcpy(sp.data() + 100, &g_tint[0], 4);
                std::memcpy(sp.data() + 104, &g_tint[1], 4);
                std::memcpy(sp.data() + 108, &g_tint[2], 4);
            }
            // uvOffset.x, block offset 24 (facts.h: uvOffset and uvScale sit
            // between flags2 at 20 and the texture-set ref at 40; 0.0 on every
            // shipped block). Only with the nudge on; see SetUniqueSkin. Every
            // type-5 block: their skin's and a feature-5 accessory's (FT col 2 = 2,
            // whose own colour below is at +100, clear of +24).
            if ((useSkinBlock || useAccSkin) && g_uniqSkin && sp.size() >= 32) {
                const float u = float((g_uniqSeq % 1024u) + 1u) * (1.0f / 16777216.0f);
                std::memcpy(sp.data() + 24, &u, 4);
            }
            // THE ACCESSORY'S OWN COLOUR, at the same three floats of the
            // 112-byte hair-tint or skin-tint block: what its live material held.
            if ((useHair || useAccSkin) && sp.size() >= 112) {
                std::memcpy(sp.data() + 100, &sh.matTint[0], 4);
                std::memcpy(sp.data() + 104, &sh.matTint[1], 4);
                std::memcpy(sp.data() + 108, &sh.matTint[2], 4);
            }
            const std::int32_t ts = shaderBlk + 1;
            std::memcpy(sp.data() + 40, &ts, 4);
            blocks[shaderBlk] = std::move(sp);
        }
        {   // THE TEXTURE SET, from a local copy. A face on the FaceGen block
            // takes slots 0-3, 6 and 7 exactly as the live set held them --
            // the set the game draws that head with, on the same shader type.
            // Any other face has slots 3 and 6 cleared here, whatever the list
            // says: a detail map under the skin or default block is what once
            // washed every shard out.
            std::vector<std::string> tx(9);
            for (std::size_t t = 0; t < 9 && t < sh.tex.size(); ++t) tx[t] = sh.tex[t];
            if (useFaceGen) {
                for (std::size_t t = 0; t < 9; ++t) tx[t].clear();
                for (std::size_t t : { 0, 1, 2, 3, 6, 7 }) tx[t] = sh.liveTex[t];
            } else if (sh.face) {
                tx[3].clear();
                tx[6].clear();
            }
            W w;
            w.u32(9);
            for (int t = 0; t < 9; ++t) {
                const std::string& p = tx[std::size_t(t)];
                w.u32(std::uint32_t(p.size()));
                w.raw(p.data(), p.size());
            }
            blocks[shaderBlk + 1] = std::move(w.b);
        }
    }

    // ---- header ----------------------------------------------------------
    W f;
    static const char kMagic[] = "Gamebryo File Format, Version 20.2.0.7\n";
    f.raw(kMagic, sizeof(kMagic) - 1);
    f.u32(0x14020007);
    f.u8(1);
    f.u32(12);
    f.u32(std::uint32_t(nBlocks));
    f.u32(100);
    f.u8(1); f.u8(0);          // author, process and export strings: each one
    f.u8(1); f.u8(0);          // counted byte that IS the terminating NUL,
    f.u8(1); f.u8(0);          // which is how the shipping files write them
    f.u16(std::uint16_t(sizeof(kTypes)/sizeof(*kTypes)));
    for (const char* t : kTypes) {
        const std::uint32_t n = std::uint32_t(std::strlen(t));
        f.u32(n); f.raw(t, n);
    }
    for (int i = 0; i < nBlocks; ++i) f.u16(tidx[i]);
    for (int i = 0; i < nBlocks; ++i) f.u32(std::uint32_t(blocks[i].size()));
    std::uint32_t maxLen = 0;
    for (const std::string& s : strs) if (s.size() > maxLen) maxLen = std::uint32_t(s.size());
    f.u32(std::uint32_t(strs.size())); f.u32(maxLen);
    for (const std::string& s : strs) { f.u32(std::uint32_t(s.size())); f.raw(s.data(), s.size()); }
    f.u32(0);
    {   std::size_t total = f.b.size() + 8;
        for (int i = 0; i < nBlocks; ++i) total += blocks[i].size();
        f.b.reserve(total); }
    for (int i = 0; i < nBlocks; ++i) f.raw(blocks[i].data(), blocks[i].size());
    f.u32(1); f.i32(0);
    return std::move(f.b);
}

// ================================================== ARTICULATED MULTI-JOINT SHARDS
//
// For severed sections spanning >= 2 anatomical segments (e.g. UpperArm->Forearm->Hand,
// Thigh->Calf->Foot, Pelvis/Chest + Head/Arms/Legs), emits a connected NiNode
// bone hierarchy initialized in the victim's live pose at cut time, per-segment
// bhkRigidBody (layer 19 L_DEBRIS_SMALL, quality 3 DEBRIS) with oriented local
// convex hulls, real bhkRagdollConstraint (169B) / bhkLimitedHingeConstraint (157B)
// links matching the skeleton's own physics, and multi-bone skinned geometry.
// Single-part shards never enter here and stay on Build()'s fast path.
namespace {

inline void MatMul(const float A[9], const float B[9], float out[9])
{
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            out[r*3 + c] = A[r*3+0]*B[0*3+c] + A[r*3+1]*B[1*3+c] + A[r*3+2]*B[2*3+c];
}
inline void MatTMul(const float A[9], const float B[9], float out[9])
{
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            out[r*3 + c] = A[0*3+r]*B[0*3+c] + A[1*3+r]*B[1*3+c] + A[2*3+r]*B[2*3+c];
}
inline void MatVec(const float A[9], const float v[3], float out[3])
{
    out[0] = A[0]*v[0] + A[1]*v[1] + A[2]*v[2];
    out[1] = A[3]*v[0] + A[4]*v[1] + A[5]*v[2];
    out[2] = A[6]*v[0] + A[7]*v[1] + A[8]*v[2];
}
inline void MatTVec(const float A[9], const float v[3], float out[3])
{
    out[0] = A[0]*v[0] + A[3]*v[1] + A[6]*v[2];
    out[1] = A[1]*v[0] + A[4]*v[1] + A[7]*v[2];
    out[2] = A[2]*v[0] + A[5]*v[1] + A[8]*v[2];
}
inline void Norm3(float v[3])
{
    const float L = std::sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (L > 1e-8f) { v[0] /= L; v[1] /= L; v[2] /= L; }
    else { v[0] = 1.0f; v[1] = 0.0f; v[2] = 0.0f; }
}
inline float Dot3(const float a[3], const float b[3])
{
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}
inline void Cross3(const float a[3], const float b[3], float out[3])
{
    out[0] = a[1]*b[2] - a[2]*b[1];
    out[1] = a[2]*b[0] - a[0]*b[2];
    out[2] = a[0]*b[1] - a[1]*b[0];
}
inline void OrthonormalizeBasis(float u0[3], float u1[3], float u2[3])
{
    Norm3(u0);
    const float d01 = Dot3(u0, u1);
    u1[0] -= u0[0]*d01; u1[1] -= u0[1]*d01; u1[2] -= u0[2]*d01;
    Norm3(u1);
    Cross3(u0, u1, u2);
    Norm3(u2);
}
inline void MatToQuat(const float R[9], float q[4])
{
    const float tr = R[0] + R[4] + R[8];
    if (tr > 0.0f) {
        const float s = 2.0f * std::sqrt(tr + 1.0f);
        q[3] = 0.25f * s;
        q[0] = (R[7] - R[5]) / s;
        q[1] = (R[2] - R[6]) / s;
        q[2] = (R[3] - R[1]) / s;
    } else if (R[0] >= R[4] && R[0] >= R[8]) {
        const float s = 2.0f * std::sqrt(std::max(1e-8f, 1.0f + R[0] - R[4] - R[8]));
        q[3] = (R[7] - R[5]) / s;
        q[0] = 0.25f * s;
        q[1] = (R[1] + R[3]) / s;
        q[2] = (R[2] + R[6]) / s;
    } else if (R[4] >= R[8]) {
        const float s = 2.0f * std::sqrt(std::max(1e-8f, 1.0f + R[4] - R[0] - R[8]));
        q[3] = (R[2] - R[6]) / s;
        q[0] = (R[1] + R[3]) / s;
        q[1] = 0.25f * s;
        q[2] = (R[5] + R[7]) / s;
    } else {
        const float s = 2.0f * std::sqrt(std::max(1e-8f, 1.0f + R[8] - R[0] - R[4]));
        q[3] = (R[3] - R[1]) / s;
        q[0] = (R[2] + R[6]) / s;
        q[1] = (R[5] + R[7]) / s;
        q[2] = 0.25f * s;
    }
    const float n = std::sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    if (n > 1e-8f) { q[0] /= n; q[1] /= n; q[2] /= n; q[3] /= n; }
    else { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; }
}

struct JointSpec {
    bool  hinge = false; // false = bhkRagdollConstraint, true = bhkLimitedHingeConstraint
    float uA0[3], uA1[3], uA2[3];
    // Ragdoll: cone, fl1, fl2, fl3, fl4, fric. Hinge: minA, maxA, fric.
    float p[6];
};

// Exact skeleton joint axes and limits (read from the game's skeleton.nif).
// Part numbering matches lattice.h:
//   1 Head, 2 Chest, 3 Abdomen,
//   4 LUpperArm, 5 LForearm, 6 LHand, 7 RUpperArm, 8 RForearm, 9 RHand,
//  10 LThigh, 11 LCalf, 12 LFoot, 13 RThigh, 14 RCalf, 15 RFoot.
static JointSpec GetJointSpec(int childPart, int parentPart)
{
    JointSpec J{};
    auto setVec = [](float dst[3], float x, float y, float z) { dst[0]=x; dst[1]=y; dst[2]=z; };
    if ((childPart == 5 && parentPart == 4) || (childPart == 8 && parentPart == 7)) {
        // Elbow: LForearm->LUpperArm, RForearm->RUpperArm
        J.hinge = true;
        setVec(J.uA0, -1.0f, 0.0f, 0.0f);
        setVec(J.uA1,  0.0f, 0.0f, 1.0f);
        setVec(J.uA2,  0.0f, 1.0f, 0.0f);
        J.p[0] = 0.0f; J.p[1] = 1.9199f; J.p[2] = 0.45f;
    } else if (childPart == 6 && parentPart == 5) {
        // Left wrist
        J.hinge = true;
        setVec(J.uA0, 1.0f, 0.0f, 0.0f);
        setVec(J.uA1, 0.0f, 1.0f, 0.0f);
        setVec(J.uA2, 0.0f, 0.0f, 1.0f);
        J.p[0] = -0.0873f; J.p[1] = 0.3491f; J.p[2] = 0.45f;
    } else if (childPart == 9 && parentPart == 8) {
        // Right wrist
        J.hinge = true;
        setVec(J.uA0,  0.984808f, 0.173648f, 0.0f);
        setVec(J.uA1, -0.173648f, 0.984808f, 0.0f);
        setVec(J.uA2,  0.0f,      0.0f,      1.0f);
        J.p[0] = -0.0873f; J.p[1] = 0.3491f; J.p[2] = 0.45f;
    } else if ((childPart == 11 && parentPart == 10) || (childPart == 14 && parentPart == 13)) {
        // Knee: LCalf->LThigh, RCalf->RThigh
        J.hinge = true;
        setVec(J.uA0, -1.0f, 0.0f, 0.0f);
        setVec(J.uA1,  0.0f, 0.0f, 1.0f);
        setVec(J.uA2,  0.0f, 1.0f, 0.0f);
        J.p[0] = -1.9199f; J.p[1] = 0.0f; J.p[2] = 0.45f;
    } else if ((childPart == 12 && parentPart == 11) || (childPart == 15 && parentPart == 14)) {
        // Ankle: LFoot->LCalf, RFoot->RCalf
        J.hinge = true;
        setVec(J.uA0, -1.0f, 0.0f,  0.0f);
        setVec(J.uA1,  0.0f, 1.0f,  0.0f);
        setVec(J.uA2,  0.0f, 0.0f, -1.0f);
        J.p[0] = -0.5959f; J.p[1] = 0.0628f; J.p[2] = 0.45f;
    } else if (childPart == 4 && parentPart == 2) {
        // Left shoulder
        J.hinge = false;
        setVec(J.uA0, 0.542203f,  0.036317f,  0.839462f);
        setVec(J.uA1, 0.036317f, -0.999145f,  0.019768f);
        setVec(J.uA2, 0.839462f,  0.019768f, -0.543058f);
        J.p[0] = 1.0472f; J.p[1] = -1.3051f; J.p[2] = 0.0873f; J.p[3] = -0.15f; J.p[4] = 0.50f; J.p[5] = 6.0f;
    } else if (childPart == 7 && parentPart == 2) {
        // Right shoulder
        J.hinge = false;
        setVec(J.uA0, -0.454957f,  0.060921f, 0.888427f);
        setVec(J.uA1, -0.013288f, -0.998010f, 0.061631f);
        setVec(J.uA2,  0.890414f,  0.016234f, 0.454862f);
        J.p[0] = 1.0472f; J.p[1] = -1.3051f; J.p[2] = 0.0800f; J.p[3] = -0.15f; J.p[4] = 0.50f; J.p[5] = 6.0f;
    } else if (childPart == 10 && parentPart == 3) {
        // Left hip
        J.hinge = false;
        setVec(J.uA0,  0.0f,  0.0f, 1.0f);
        setVec(J.uA1, -1.0f,  0.0f, 0.0f);
        setVec(J.uA2,  0.0f, -1.0f, 0.0f);
        J.p[0] = 0.7854f; J.p[1] = -0.50f; J.p[2] = 0.50f; J.p[3] = -0.80f; J.p[4] = 0.80f; J.p[5] = 6.0f;
    } else if (childPart == 13 && parentPart == 3) {
        // Right hip
        J.hinge = false;
        setVec(J.uA0, 0.0f, 0.0f, 1.0f);
        setVec(J.uA1, 1.0f, 0.0f, 0.0f);
        setVec(J.uA2, 0.0f, 1.0f, 0.0f);
        J.p[0] = 0.7854f; J.p[1] = -0.50f; J.p[2] = 0.50f; J.p[3] = -0.80f; J.p[4] = 0.80f; J.p[5] = 6.0f;
    } else if (childPart == 2 && parentPart == 3) {
        // Waist / Spine (Chest -> Abdomen)
        J.hinge = false;
        setVec(J.uA0,  0.0f, 0.0f, 1.0f);
        setVec(J.uA1,  0.0f, 1.0f, 0.0f);
        setVec(J.uA2, -1.0f, 0.0f, 0.0f);
        J.p[0] = 0.35f; J.p[1] = -0.45f; J.p[2] = 0.45f; J.p[3] = -0.25f; J.p[4] = 0.25f; J.p[5] = 8.0f;
    } else if (childPart == 1 && (parentPart == 2 || parentPart == 3)) {
        // Neck/Head
        J.hinge = false;
        setVec(J.uA0, 0.0f, 0.0f, 1.0f);
        setVec(J.uA1, 1.0f, 0.0f, 0.0f);
        setVec(J.uA2, 0.0f, 1.0f, 0.0f);
        J.p[0] = 0.55f; J.p[1] = -0.52f; J.p[2] = 0.52f; J.p[3] = -0.50f; J.p[4] = 0.50f; J.p[5] = 6.0f;
    } else {
        // Fallback connected ragdoll joint
        J.hinge = false;
        setVec(J.uA0, 0.0f, 0.0f, 1.0f);
        setVec(J.uA1, 1.0f, 0.0f, 0.0f);
        setVec(J.uA2, 0.0f, 1.0f, 0.0f);
        J.p[0] = 0.85f; J.p[1] = -0.50f; J.p[2] = 0.50f; J.p[3] = -0.50f; J.p[4] = 0.50f; J.p[5] = 4.0f;
    }
    return J;
}

}  // namespace

std::vector<std::uint8_t> BuildArticulated(const Chunk& c, const ArticPose& pose,
                                           float* massOut, int* outBones, int* outJoints)
{
    if (outBones) *outBones = 0;
    if (outJoints) *outJoints = 0;
    if (pose.bones.size() < 2) return Build(c, massOut);

    std::vector<Shape> shapes = c.shapes;
    g_lastBuild = BuildStat{};

    if (g_faceDedup) {
        std::vector<Shape> kept;
        kept.reserve(shapes.size());
        for (Shape& s : shapes) {
            bool dup = false;
            if (s.accessory)
                for (const Shape& k : kept) {
                    if (!k.accessory) continue;
                    if (k.desc != s.desc || k.vsize != s.vsize || k.feature != s.feature
                        || k.hasMatTint != s.hasMatTint || k.skin != s.skin || k.face != s.face
                        || k.layer != s.layer || k.solid != s.solid || k.blood != s.blood) continue;
                    if (s.hasMatTint && (k.matTint[0] != s.matTint[0] || k.matTint[1] != s.matTint[1]
                                         || k.matTint[2] != s.matTint[2])) continue;
                    if (k.vdata != s.vdata || k.tris != s.tris || k.tex != s.tex || k.liveTex != s.liveTex) continue;
                    dup = true;
                    break;
                }
            if (dup) { ++g_lastBuild.dedup; continue; }
            kept.push_back(std::move(s));
        }
        shapes.swap(kept);
    }
    Solidify(shapes, c.rindWorn);
    for (Shape& s : shapes) {
        const bool needNormals = s.accessory && !(s.desc & (std::uint64_t(1) << 47)) && UVOff(s.desc) != 8;
        const bool needSkin    = (SkinOff(s.desc) + 12u > s.vsize) || ((s.desc & (std::uint64_t(1) << 50)) == 0);
        if ((needNormals || needSkin) && UVOff(s.desc) != 8) {
            const std::uint64_t before = s.desc;
            ToMeat(s);
            if (s.accessory && s.desc != before) ++g_lastBuild.normals;
        }
    }
    ++g_uniqSeq;
    const std::size_t nShapes = shapes.size();
    if (!nShapes) { g_lastBuild.why = "it holds no shapes"; return {}; }
    if (nShapes > kShapeCeiling) { g_lastBuild.why = "more shapes than the ceiling"; return {}; }
    for (const Shape& s : shapes)
        if (!s.vsize || s.vdata.size() % s.vsize) { g_lastBuild.why = "a shape whose records do not divide by its stride"; return {}; }

    const std::size_t K = pose.bones.size();
    if (K > 64) { g_lastBuild.why = "too many articulated bones"; return {}; }

    // Count dominant-bone vertices across all shapes so we know which bones have real geometry.
    std::vector<std::uint32_t> boneVertCount(K, 0);
    for (const Shape& sh : shapes) {
        const std::uint32_t so = SkinOff(sh.desc);
        if (so + 12 > sh.vsize) continue;
        const std::uint32_t nV = std::uint32_t(sh.vdata.size() / sh.vsize);
        for (std::uint32_t v = 0; v < nV; ++v) {
            const std::uint8_t* rec = sh.vdata.data() + std::size_t(v) * sh.vsize;
            const std::uint16_t* wh = reinterpret_cast<const std::uint16_t*>(rec + so);
            const std::uint8_t*  bi = rec + so + 8;
            float bestW = -1.0f;
            std::size_t bestB = 0;
            for (int k = 0; k < 4; ++k) {
                const float w = HalfToFloat(wh[k]);
                if (w > bestW && bi[k] < K) { bestW = w; bestB = bi[k]; }
            }
            if (bestW > 0.0f) ++boneVertCount[bestB];
        }
    }
    int activeBonesWithVerts = 0;
    for (std::size_t b = 0; b < K; ++b) if (boneVertCount[b] > 0) ++activeBonesWithVerts;
    if (activeBonesWithVerts < 2) {
        // Only one bone actually owns vertices; single-body fast path is exact.
        return Build(c, massOut);
    }

    constexpr float kHavok = 69.9904f;
    // ---- Compute model-space transforms (M_i, P_i) for each bone ---------
    // P_i = spawnR^T * (liveT_i - liveT_0), M_i = spawnR^T * liveR_i
    const float* rootLiveT = pose.bones[0].liveT;
    struct BoneModel {
        float M[9];
        float P[3];
        float skinToBoneR[9];
        float skinToBoneT[3];
        float localVertMin[3];
        float localVertMax[3];
        std::vector<float> localPts; // x,y,z in bone local frame for OBB
        float hullE[3][3];
        float hullLo[3];
        float hullHi[3];
        float com[3];
        float mass = 4.0f;
        float inertia[3] = {0.05f, 0.05f, 0.05f};
        float bsCenter[3] = {0,0,0};
        float bsRad = 5.0f;
    };
    std::vector<BoneModel> bm(K);
    for (std::size_t i = 0; i < K; ++i) {
        const ArticBone& ab = pose.bones[i];
        MatTMul(pose.spawnR, ab.liveR, bm[i].M);
        const float dT[3] = { ab.liveT[0] - rootLiveT[0], ab.liveT[1] - rootLiveT[1], ab.liveT[2] - rootLiveT[2] };
        MatTVec(pose.spawnR, dT, bm[i].P);
        // skinToBone = (bindR^T, -bindR^T * bindT)
        for (int r = 0; r < 3; ++r)
            for (int col = 0; col < 3; ++col)
                bm[i].skinToBoneR[r*3 + col] = ab.bindR[col*3 + r];
        float negT[3] = { -ab.bindT[0], -ab.bindT[1], -ab.bindT[2] };
        MatVec(bm[i].skinToBoneR, negT, bm[i].skinToBoneT);
        for (int a = 0; a < 3; ++a) { bm[i].localVertMin[a] = 1e30f; bm[i].localVertMax[a] = -1e30f; }
    }

    // Gather vertices per dominant bone in bone local frame for per-bone OBB & mass
    for (const Shape& sh : shapes) {
        if (sh.blood) continue;
        const std::uint32_t so = SkinOff(sh.desc);
        if (so + 12 > sh.vsize) continue;
        const std::uint32_t nV = std::uint32_t(sh.vdata.size() / sh.vsize);
        for (std::uint32_t v = 0; v < nV; ++v) {
            const std::uint8_t* rec = sh.vdata.data() + std::size_t(v) * sh.vsize;
            const std::uint16_t* wh = reinterpret_cast<const std::uint16_t*>(rec + so);
            const std::uint8_t*  bi = rec + so + 8;
            float bestW = -1.0f;
            std::size_t bestB = 0;
            for (int k = 0; k < 4; ++k) {
                const float w = HalfToFloat(wh[k]);
                if (w > bestW && bi[k] < K) { bestW = w; bestB = bi[k]; }
            }
            float bp[3], lp[3];
            PosOf(rec, sh.desc, bp);
            MatVec(bm[bestB].skinToBoneR, bp, lp);
            lp[0] += bm[bestB].skinToBoneT[0];
            lp[1] += bm[bestB].skinToBoneT[1];
            lp[2] += bm[bestB].skinToBoneT[2];
            bm[bestB].localPts.push_back(lp[0]);
            bm[bestB].localPts.push_back(lp[1]);
            bm[bestB].localPts.push_back(lp[2]);
        }
    }

    float totalMass = 0.0f;
    for (std::size_t i = 0; i < K; ++i) {
        BoneModel& B = bm[i];
        const std::size_t np = B.localPts.size() / 3;
        if (np >= 4) {
            double sx=0, sy=0, sz=0;
            for (std::size_t k = 0; k < np; ++k) {
                sx += B.localPts[k*3]; sy += B.localPts[k*3+1]; sz += B.localPts[k*3+2];
            }
            B.com[0] = float(sx/np); B.com[1] = float(sy/np); B.com[2] = float(sz/np);
            double cov[3][3] = {}, E[3][3];
            for (std::size_t k = 0; k < np; ++k) {
                const double d[3] = { B.localPts[k*3]-B.com[0], B.localPts[k*3+1]-B.com[1], B.localPts[k*3+2]-B.com[2] };
                for (int a=0; a<3; ++a) for (int b=0; b<3; ++b) cov[a][b] += d[a]*d[b];
            }
            Jacobi3(cov, E);
            for (int a=0; a<3; ++a) for (int b=0; b<3; ++b) B.hullE[a][b] = float(E[a][b]);
            float lo[3]={1e30f,1e30f,1e30f}, hi[3]={-1e30f,-1e30f,-1e30f};
            for (std::size_t k = 0; k < np; ++k) {
                const float d[3] = { B.localPts[k*3], B.localPts[k*3+1], B.localPts[k*3+2] };
                for (int a=0; a<3; ++a) {
                    const float t = d[0]*B.hullE[0][a] + d[1]*B.hullE[1][a] + d[2]*B.hullE[2][a];
                    if (t < lo[a]) lo[a] = t;
                    if (t > hi[a]) hi[a] = t;
                }
            }
            for (int a=0; a<3; ++a) {
                if (hi[a] - lo[a] < 3.0f) {
                    const float mid = 0.5f * (lo[a] + hi[a]);
                    lo[a] = mid - 1.5f; hi[a] = mid + 1.5f;
                }
                B.hullLo[a] = lo[a]; B.hullHi[a] = hi[a];
            }
            float maxR2 = 0.0f;
            for (std::size_t k = 0; k < np; ++k) {
                const float dx = B.localPts[k*3] - B.com[0];
                const float dy = B.localPts[k*3+1] - B.com[1];
                const float dz = B.localPts[k*3+2] - B.com[2];
                const float r2 = dx*dx + dy*dy + dz*dz;
                if (r2 > maxR2) maxR2 = r2;
            }
            B.bsCenter[0] = B.com[0]; B.bsCenter[1] = B.com[1]; B.bsCenter[2] = B.com[2];
            B.bsRad = std::max(2.0f, std::sqrt(maxR2));
        } else {
            // Minimal fallback box for a sparse bridge bone
            B.com[0] = B.com[1] = B.com[2] = 0.0f;
            for (int a=0; a<3; ++a) {
                for (int b=0; b<3; ++b) B.hullE[a][b] = (a==b) ? 1.0f : 0.0f;
                B.hullLo[a] = -2.0f; B.hullHi[a] = 2.0f;
            }
            B.bsRad = 3.5f;
        }
        const float lx = (B.hullHi[0] - B.hullLo[0]) / kHavok;
        const float ly = (B.hullHi[1] - B.hullLo[1]) / kHavok;
        const float lz = (B.hullHi[2] - B.hullLo[2]) / kHavok;
        const float boxVol = lx * ly * lz;
        float m = float(20.0 * (0.5 * double(boxVol) / 0.0047763));
        if (m < 2.0f) m = 2.0f;
        if (m > 40.0f) m = 40.0f;
        B.mass = m;
        B.inertia[0] = std::max(0.01f, (m / 12.0f) * (ly*ly + lz*lz));
        B.inertia[1] = std::max(0.01f, (m / 12.0f) * (lx*lx + lz*lz));
        B.inertia[2] = std::max(0.01f, (m / 12.0f) * (lx*lx + ly*ly));
        totalMass += m;
    }
    if (massOut) *massOut = totalMass;

    // ---- String & type tables --------------------------------------------
    std::vector<std::string> strs = { "FleshArtic", "BSX" };
    std::vector<int> boneStrIdx(K);
    for (std::size_t i = 0; i < K; ++i) {
        boneStrIdx[i] = int(strs.size());
        strs.push_back(pose.bones[i].name);
    }
    std::vector<int> physStrIdx(K, -1);
    for (std::size_t i = 1; i < K; ++i) {
        char pbuf[16];
        std::snprintf(pbuf, sizeof(pbuf), "Phys_%02u", unsigned(i));
        physStrIdx[i] = int(strs.size());
        strs.push_back(pbuf);
    }
    std::vector<int> shapeStrIdx(nShapes);
    for (std::size_t s = 0; s < nShapes; ++s) {
        shapeStrIdx[s] = int(strs.size());
        strs.push_back(shapes[s].name);
    }

    static const char* kTypes[] = {
        "BSFadeNode", "BSXFlags", "NiNode", "bhkCollisionObject", "bhkRigidBody",
        "bhkConvexVerticesShape", "bhkRagdollConstraint", "bhkLimitedHingeConstraint",
        "BSTriShape", "NiSkinInstance", "NiSkinData", "NiSkinPartition",
        "BSLightingShaderProperty", "BSShaderTextureSet", "NiAlphaProperty",
    };
    enum {
        tFade, tBSX, tNode, tColl, tRigid, tHull, tRagdoll, tHinge,
        tTri, tDSI, tSkinD, tSkinP, tShader, tTexSet, tAlpha
    };

    // Assign block indices (dynamic clutter ragdoll topology matching humanskullfull.nif / trollskull.nif
    // AND strict vanilla PostLinkObject dependency order: Shape < bhkRigidBody < Constraint < bhkCollisionObject):
    //   0: BSFadeNode (coll=boneCollBlk[0], targ=0; owns boneNodeBlk[0], physNodeBlk[1..K-1], skinned BSTriShapes)
    //   1: BSXFlags (202)
    //   Bone 0: bhkConvexVerticesShape, bhkRigidBody(L19, Q4), bhkCollisionObject(targ=0), boneNodeBlk[0](coll=-1)
    //   Bone i>=1: physNodeBlk[i](coll=boneCollBlk[i], locT=B.P, locR=Id, ch=[boneNodeBlk[i]]),
    //              bhkConvexVerticesShape, bhkRigidBody(L19, Q4), Constraint(e0=i, e1=par), bhkCollisionObject(targ=physNodeBlk[i]), boneNodeBlk[i](coll=-1)
    //   Shape s: BSTriShape, NiSkinInstance (skelRoot=0), NiSkinData, NiSkinPartition, Shader, TexSet (6 blocks)
    //   Alpha blocks: 0..M
    std::vector<int> physNodeBlk(K, -1), boneNodeBlk(K), boneCollBlk(K), boneRbBlk(K), boneHullBlk(K), boneConstrBlk(K, -1);
    std::vector<bool> boneConstrHinge(K, false);
    int nextBlock = 2;
    for (std::size_t i = 0; i < K; ++i) {
        if (i > 0) physNodeBlk[i] = nextBlock++;
        boneHullBlk[i] = nextBlock++;
        boneRbBlk[i]   = nextBlock++;
        if (i > 0) {
            const int par = (pose.bones[i].parent >= 0 && std::size_t(pose.bones[i].parent) < i) ? pose.bones[i].parent : 0;
            boneConstrHinge[i] = GetJointSpec(pose.bones[i].part, pose.bones[std::size_t(par)].part).hinge;
            boneConstrBlk[i] = nextBlock++;
        }
        boneCollBlk[i] = nextBlock++;
        boneNodeBlk[i] = nextBlock++;
    }
    std::vector<int> shapeBase(nShapes);
    for (std::size_t s = 0; s < nShapes; ++s) {
        shapeBase[s] = nextBlock;
        nextBlock += 6;
    }

    bool anyBlood = false;
    for (const Shape& sh : shapes) if (sh.blood) anyBlood = true;
    const int alphaBase = nextBlock;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> alphaPairs;
    std::vector<int> alphaOf(nShapes, -1);
    auto alphaSlot = [&](std::uint16_t fl, std::uint8_t thr) -> int {
        for (std::size_t i = 0; i < alphaPairs.size(); ++i)
            if (alphaPairs[i].first == fl && alphaPairs[i].second == thr) return alphaBase + int(i);
        alphaPairs.emplace_back(fl, thr);
        return alphaBase + int(alphaPairs.size()) - 1;
    };
    if (anyBlood)
        for (std::size_t s = 0; s < nShapes; ++s)
            if (shapes[s].blood) alphaOf[s] = alphaSlot(0x12EC, 40);
    if (g_faceCutout == 1)
        for (std::size_t s = 0; s < nShapes; ++s)
            if (!shapes[s].blood && shapes[s].accessory && shapes[s].feature == 6) {
                alphaOf[s] = alphaSlot(0x12EC, 128);
                ++g_lastBuild.cutout;
            }

    const int nBlocks = alphaBase + int(alphaPairs.size());
    std::vector<std::uint16_t> tidx(nBlocks);
    std::vector<std::vector<std::uint8_t>> blocks(nBlocks);
    tidx[0] = tFade; tidx[1] = tBSX;
    for (std::size_t i = 0; i < K; ++i) {
        if (i > 0) tidx[physNodeBlk[i]] = tNode;
        tidx[boneNodeBlk[i]] = tNode;
        tidx[boneCollBlk[i]] = tColl;
        tidx[boneRbBlk[i]]   = tRigid;
        tidx[boneHullBlk[i]] = tHull;
        if (i > 0) tidx[boneConstrBlk[i]] = boneConstrHinge[i] ? tHinge : tRagdoll;
    }
    for (std::size_t s = 0; s < nShapes; ++s) {
        const int b = shapeBase[s];
        tidx[b] = tTri; tidx[b+1] = tDSI; tidx[b+2] = tSkinD; tidx[b+3] = tSkinP;
        tidx[b+4] = tShader; tidx[b+5] = tTexSet;
    }
    for (std::size_t i = 0; i < alphaPairs.size(); ++i) {
        tidx[alphaBase + int(i)] = tAlpha;
        W w; w.i32(-1); w.u32(0); w.i32(-1); w.u16(alphaPairs[i].first); w.u8(alphaPairs[i].second);
        blocks[alphaBase + int(i)] = std::move(w.b);
    }

    {   // Block 0: BSFadeNode root (coll=boneCollBlk[0]) -> owns [boneNodeBlk[0], physNodeBlk[1..K-1], shapeBase[0..nShapes-1]]
        W w;
        w.i32(0); w.u32(1); w.i32(1); w.i32(-1);
        w.avxform();
        w.i32(boneCollBlk[0]);
        w.u32(std::uint32_t(K + nShapes));
        w.i32(boneNodeBlk[0]);
        for (std::size_t i = 1; i < K; ++i) w.i32(physNodeBlk[i]);
        for (std::size_t s = 0; s < nShapes; ++s) w.i32(shapeBase[s]);
        w.u32(0);
        blocks[0] = std::move(w.b);
    }
    {   // Block 1: BSXFlags 202 = Havok|Complex|Dynamic|Articulated (matches humanskullfull/trollskull)
        W w; w.i32(1); w.u32(202); blocks[1] = std::move(w.b);
    }

    for (std::size_t i = 0; i < K; ++i) {
        const BoneModel& B = bm[i];
        const int par = (i == 0) ? -1 : ((pose.bones[i].parent >= 0 && std::size_t(pose.bones[i].parent) < i) ? pose.bones[i].parent : 0);

        // Physics driver NiNode for child bones (locT = B.P, locR = Identity, coll = boneCollBlk[i])
        if (i > 0) {
            W w;
            w.i32(physStrIdx[i]); w.u32(0); w.i32(-1);
            w.u32(0x0008000Eu);
            w.f32(B.P[0]); w.f32(B.P[1]); w.f32(B.P[2]);
            w.ident9();
            w.f32(1.0f);
            w.i32(boneCollBlk[i]);
            w.u32(1);
            w.i32(boneNodeBlk[i]);
            w.u32(0);
            blocks[physNodeBlk[i]] = std::move(w.b);
        }
        // Skin/telemetry bone NiNode (locT = (0,0,0), locR = B.M, coll = -1)
        {
            W w;
            w.i32(boneStrIdx[i]); w.u32(0); w.i32(-1);
            w.u32(0x0008000Eu);
            w.f32(0.0f); w.f32(0.0f); w.f32(0.0f);
            for (int k = 0; k < 9; ++k) w.f32(B.M[k]);
            w.f32(1.0f);
            w.i32(-1);
            w.u32(0);
            w.u32(0);
            blocks[boneNodeBlk[i]] = std::move(w.b);
        }
        // bhkCollisionObject (targ = i==0 ? 0 : physNodeBlk[i])
        {
            W w;
            w.i32(i == 0 ? 0 : physNodeBlk[i]);
            w.u16(0x81);
            w.i32(boneRbBlk[i]);
            blocks[boneCollBlk[i]] = std::move(w.b);
        }
        // bhkConvexVerticesShape rotated by B.M into phys/BSFadeNode frame (where rigid body q = Identity)
        float hullE_phys[3][3];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                hullE_phys[r][c] = B.M[r*3 + 0]*B.hullE[0][c] + B.M[r*3 + 1]*B.hullE[1][c] + B.M[r*3 + 2]*B.hullE[2][c];
        {
            W w;
            std::uint8_t hullHdr[32];
            std::memcpy(hullHdr, kTplHullHead, sizeof(hullHdr));
            const float hullRad = 0.02f;
            std::memcpy(hullHdr + 4, &hullRad, 4);
            w.raw(hullHdr, sizeof(hullHdr));
            w.u32(8);
            for (int vi = 0; vi < 8; ++vi) {
                const float t0 = (vi & 1) ? B.hullHi[0] : B.hullLo[0];
                const float t1 = (vi & 2) ? B.hullHi[1] : B.hullLo[1];
                const float t2 = (vi & 4) ? B.hullHi[2] : B.hullLo[2];
                w.f32((t0*hullE_phys[0][0] + t1*hullE_phys[0][1] + t2*hullE_phys[0][2]) / kHavok);
                w.f32((t0*hullE_phys[1][0] + t1*hullE_phys[1][1] + t2*hullE_phys[1][2]) / kHavok);
                w.f32((t0*hullE_phys[2][0] + t1*hullE_phys[2][1] + t2*hullE_phys[2][2]) / kHavok);
                w.f32(0.0f);
                // The same corner in the piece's root frame, for the placer's
                // floor rule: this body's node sits at B.P under the root with
                // no rotation of its own (bone 0's B.P is zero).
                const float cx = B.P[0] + (t0*hullE_phys[0][0] + t1*hullE_phys[0][1] + t2*hullE_phys[0][2]);
                const float cy = B.P[1] + (t0*hullE_phys[1][0] + t1*hullE_phys[1][1] + t2*hullE_phys[1][2]);
                const float cz = B.P[2] + (t0*hullE_phys[2][0] + t1*hullE_phys[2][1] + t2*hullE_phys[2][2]);
                g_lastBuild.hullZH.push_back(cz);
                g_lastBuild.hullZH.push_back(std::sqrt(cx*cx + cy*cy));
            }
            if (hullRad * kHavok > g_lastBuild.hullRadius) g_lastBuild.hullRadius = hullRad * kHavok;
            w.u32(6);
            for (int a = 0; a < 3; ++a)
                for (int sgn = 0; sgn < 2; ++sgn) {
                    const float s2 = sgn ? 1.0f : -1.0f;
                    w.f32(s2 * hullE_phys[0][a]); w.f32(s2 * hullE_phys[1][a]); w.f32(s2 * hullE_phys[2][a]);
                    w.f32((sgn ? -B.hullHi[a] : B.hullLo[a]) / kHavok);
                }
            blocks[boneHullBlk[i]] = std::move(w.b);
        }
        // bhkRigidBody (250 + 4*nC bytes, laid out as in the game's humanskullfull, trollskull and desecratedstormcloak meshes)
        {
            std::vector<std::uint8_t> rb(kTplRigidBody, kTplRigidBody + sizeof(kTplRigidBody));
            const std::int32_t shpRef = boneHullBlk[i];
            std::memcpy(rb.data() + 0, &shpRef, 4);
            // Clean havokFilter (+4) and havokFilterCopy (+36): layer 19 (L_DEBRIS_SMALL), part 0 and the
            // Linked Group bit (0x80) clear. Measured in game: the engine gives every body of one piece the
            // same collision group, and with that bit clear the bodies of one piece do not collide with
            // each other (their boxes pass through each other), so each limb collides with the world and
            // only its joints hold it to the rest of the piece. Each hull is a box round the vertices that
            // follow its bone, so in the pose of the cut the boxes of limbs that meet (spine and thigh,
            // head and upper arm) already overlap. With the bit set they collided, and the solver pushed
            // them apart against the joints, holding waists and necks open and feeding energy into pieces
            // that should settle. The price is that one limb can sink into another limb of the same piece.
            const std::uint8_t hf[4] = { 19u, 0u, 0u, 0u };
            std::memcpy(rb.data() + 4,  hf, 4);
            std::memcpy(rb.data() + 36, hf, 4);
            static const std::uint8_t kZero4[4]   = { 0, 0, 0, 0 };
            static const std::uint8_t kResp4[4]   = { 1, 0, 0, 0 };
            static const std::uint8_t kBroad4[4]  = { 1, 0, 0xFF, 0xFF };
            static const std::uint8_t kTail16[16] = { 0,0,3,0, 0,0,0,0, 0,0,0x80,0x3F, 0,0,0,0 };
            std::memcpy(rb.data() + 8,   kZero4,  4);
            std::memcpy(rb.data() + 12,  kResp4,  4);
            std::memcpy(rb.data() + 28,  kBroad4, 4);
            std::memcpy(rb.data() + 32,  kZero4,  4);
            std::memcpy(rb.data() + 40,  kZero4,  4);
            std::memcpy(rb.data() + 48,  kBroad4, 4);
            rb[224] = 3;   // MO_SYS_BOX_INERTIA
            rb[225] = 1;   // DEACTIVATOR_NEVER
            rb[226] = 2;   // SOLVER_DEACTIVATION_LOW
            rb[227] = 4;   // MO_QUAL_MOVING (matches 6/6 vanilla articulated ragdolls)
            std::memcpy(rb.data() + 228, kTail16, 16);
            const float tr[4] = { B.P[0] / kHavok, B.P[1] / kHavok, B.P[2] / kHavok, 0.0f };
            const float q[4]  = { 0.0f, 0.0f, 0.0f, 1.0f };
            std::memcpy(rb.data() + 52, tr, 16);
            std::memcpy(rb.data() + 68, q, 16);
            float I_phys[3];
            for (int a = 0; a < 3; ++a) {
                I_phys[a] = std::max(0.01f,
                    hullE_phys[a][0]*hullE_phys[a][0]*B.inertia[0] +
                    hullE_phys[a][1]*hullE_phys[a][1]*B.inertia[1] +
                    hullE_phys[a][2]*hullE_phys[a][2]*B.inertia[2]);
            }
            std::memcpy(rb.data() + 116, &I_phys[0], 4);
            std::memcpy(rb.data() + 136, &I_phys[1], 4);
            std::memcpy(rb.data() + 156, &I_phys[2], 4);
            float com_phys[3];
            MatVec(B.M, B.com, com_phys);
            const float comH[4] = { com_phys[0] / kHavok, com_phys[1] / kHavok, com_phys[2] / kHavok, 0.0f };
            std::memcpy(rb.data() + 164, comH, 16);
            std::memcpy(rb.data() + 180, &B.mass, 4);
            const float linD = 0.15f, angD = 0.25f;
            std::memcpy(rb.data() + 184, &linD, 4);
            std::memcpy(rb.data() + 188, &angD, 4);
            if (i > 0) {
                const std::uint32_t nC = 1;
                const std::int32_t cRef = boneConstrBlk[i];
                std::memcpy(rb.data() + 244, &nC, 4);
                std::uint8_t flagsTail[2] = { rb[248], rb[249] };
                rb.resize(254);
                std::memcpy(rb.data() + 248, &cRef, 4);
                rb[252] = flagsTail[0]; rb[253] = flagsTail[1];
            }
            blocks[boneRbBlk[i]] = std::move(rb);
        }
        // Constraint (i > 0): both A and B physics bodies live in BSFadeNode-aligned frame (q = Identity)
        if (i > 0) {
            const ArticBone& ab = pose.bones[i];
            const ArticBone& pb = pose.bones[std::size_t(par)];
            const BoneModel& P = bm[std::size_t(par)];
            JointSpec JS = GetJointSpec(ab.part, pb.part);

            float pJ[3];
            if (ab.hasPivotW) {
                const float d[3] = { ab.pivotW[0] - rootLiveT[0], ab.pivotW[1] - rootLiveT[1], ab.pivotW[2] - rootLiveT[2] };
                MatTVec(pose.spawnR, d, pJ);
            } else {
                pJ[0] = B.P[0]; pJ[1] = B.P[1]; pJ[2] = B.P[2];
            }
            const float pvA[3] = { (pJ[0] - B.P[0]) / kHavok, (pJ[1] - B.P[1]) / kHavok, (pJ[2] - B.P[2]) / kHavok };
            const float pvB[3] = { (pJ[0] - P.P[0]) / kHavok, (pJ[1] - P.P[1]) / kHavok, (pJ[2] - P.P[2]) / kHavok };

            // Transform JS.uA from child bind frame -> world bind -> parent bind frame -> phys frame (P.M * uB, B.M * uA)
            float uB0_b[3], uB1_b[3], uB2_b[3], tmp[3];
            MatVec(ab.bindR, JS.uA0, tmp); MatTVec(pb.bindR, tmp, uB0_b);
            MatVec(ab.bindR, JS.uA1, tmp); MatTVec(pb.bindR, tmp, uB1_b);
            MatVec(ab.bindR, JS.uA2, tmp); MatTVec(pb.bindR, tmp, uB2_b);

            float uA0[3], uA1[3], uA2[3], uB0[3], uB1[3], uB2[3];
            MatVec(B.M, JS.uA0, uA0); MatVec(B.M, JS.uA1, uA1); MatVec(B.M, JS.uA2, uA2);
            MatVec(P.M, uB0_b,  uB0); MatVec(P.M, uB1_b,  uB1); MatVec(P.M, uB2_b,  uB2);
            OrthonormalizeBasis(uA0, uA1, uA2);
            OrthonormalizeBasis(uB0, uB1, uB2);

            // Auto-widen angular limits slightly if live pose starts beyond rest limits (phys R = Identity -> wA = uA, wB = uB)
            W w;
            w.u32(2);
            w.i32(boneRbBlk[i]);
            w.i32(boneRbBlk[std::size_t(par)]);
            w.u32(1);
            auto wVec4 = [&](const float v[3]) { w.f32(v[0]); w.f32(v[1]); w.f32(v[2]); w.f32(0.0f); };
            wVec4(uA0); wVec4(uA1); wVec4(uA2); wVec4(pvA);
            wVec4(uB0); wVec4(uB1); wVec4(uB2); wVec4(pvB);
            if (JS.hinge) {
                const float curAng = std::atan2(-Dot3(uA2, uB1), Dot3(uA2, uB2));
                if (curAng < JS.p[0]) JS.p[0] = std::max(-3.10f, curAng - 0.05f);
                if (curAng > JS.p[1]) JS.p[1] = std::min( 3.10f, curAng + 0.05f);
                w.f32(JS.p[0]); w.f32(JS.p[1]); w.f32(JS.p[2]);
                w.u8(0);
            } else {
                const float dTw = std::max(-1.0f, std::min(1.0f, Dot3(uA0, uB0)));
                const float coneAng = std::acos(dTw);
                if (coneAng > JS.p[0]) JS.p[0] = std::min(1.55f, coneAng + 0.08f);
                for (int k = 0; k < 6; ++k) w.f32(JS.p[k]);
                w.u8(0);
            }
            blocks[boneConstrBlk[i]] = std::move(w.b);
        }
    }

    g_lastBuild.rigid  = false;
    g_lastBuild.shapes = int(nShapes);

    // ---- Skinned shapes (every shape stays 6-block skinned across K bones) --
    for (std::size_t s = 0; s < nShapes; ++s) {
        const Shape& sh = shapes[s];
        const int b = shapeBase[s];
        const std::uint32_t nV = std::uint32_t(sh.vdata.size() / sh.vsize);
        const std::uint32_t nT = std::uint32_t(sh.tris.size() / 3);
        if (!nV || !nT || nV > 0xFFFF || nT > 0xFFFF) {
            g_lastBuild.why = "a shape with no triangles, or past 65,535 vertices or triangles";
            return {};
        }
        const std::uint32_t so = SkinOff(sh.desc);
        if (so + 12 > sh.vsize) {
            g_lastBuild.why = "a shape whose skin block does not fit its records";
            return {};
        }

        const bool haveSkinTex  = sh.tex.size() > 7 && !sh.tex[2].empty() && !sh.tex[7].empty();
        const bool useFaceGen   = g_faceMaps == 1 && sh.face && FaceGenTexOK(sh.liveTex);
        const bool hasNormals   = (sh.desc & (std::uint64_t(1) << 47)) != 0;
        const bool useHair      = g_faceHair >= 1 && sh.accessory && !sh.skin && sh.feature == 6
                                  && sh.hasMatTint && hasNormals;
        const bool accMsn       = sh.tex.size() > 1 && sh.tex[1].size() >= 8
                                  && EndsWithI(sh.tex[1], "_msn.dds");
        const bool useAccSkin   = g_faceHair >= 2 && sh.accessory && !sh.skin && sh.feature == 5
                                  && sh.hasMatTint && hasNormals && !accMsn
                                  && (sh.desc & (std::uint64_t(1) << 49)) == 0;
        const bool useSkinBlock = sh.skin && haveSkinTex && g_skinShader == 1
                                  && g_haveTint && !useFaceGen;
        const bool tintDefault  = g_vcTint && g_haveTint && sh.skin && !useSkinBlock && !useFaceGen
                                  && (sh.desc & (std::uint64_t(1) << 49)) == 0 && (so + 4u) <= 60u;

        if (sh.skin) ++g_lastBuild.skinShapes;
        if (tintDefault || useSkinBlock || useFaceGen) ++g_lastBuild.tinted;
        if (useSkinBlock) ++g_lastBuild.skinBlock;
        if (useFaceGen) ++g_lastBuild.faceGen;
        if (useHair) ++g_lastBuild.hairTint;
        if (useAccSkin) ++g_lastBuild.accSkin;

        // Build vertex buffer: preserve source layout & multi-bone weights/indices,
        // inserting vertex colour before skinning ONLY if tintDefault (rare S 0 case).
        std::uint64_t desc = sh.desc;
        std::uint32_t vsz  = sh.vsize;
        std::uint32_t dso  = so;
        if (tintDefault) {
            // Move skinning block +4 bytes so colour lane fits at `so`
            dso = so + 4u;
            vsz = sh.vsize + 4u;
            desc &= ~(std::uint64_t(0xF) << 24);
            desc |=  (std::uint64_t((so / 4u) & 0xFu) << 24);
            desc &= ~(std::uint64_t(0xF) << 28);
            desc |=  (std::uint64_t((dso / 4u) & 0xFu) << 28);
            desc &= ~std::uint64_t(0xF);
            desc |=   std::uint64_t((vsz / 4u) & 0xFu);
            desc |=  (std::uint64_t(1) << 49);
        }
        const float vcol[3] = { SkinVertexColour(0) * g_tintGain,
                                SkinVertexColour(1) * g_tintGain,
                                SkinVertexColour(2) * g_tintGain };
        const std::uint8_t col[4] = { Byte255(vcol[0]), Byte255(vcol[1]), Byte255(vcol[2]), 0xFF };
        std::vector<std::uint8_t> vd(std::size_t(nV) * vsz, 0);

        // Per-bone vertex weights for NiSkinData AND per-vertex 4-float weights/indices for NiSkinPartition
        std::vector<std::vector<std::pair<std::uint16_t, float>>> boneVerts(K);
        std::vector<float> partWeights(std::size_t(nV) * 4, 0.0f);
        std::vector<std::uint8_t> partIdx(std::size_t(nV) * 4, 0);

        float pxa=1e30f,pxb=-1e30f,pya=1e30f,pyb=-1e30f,pza=1e30f,pzb=-1e30f;
        for (std::uint32_t i = 0; i < nV; ++i) {
            const std::uint8_t* src = sh.vdata.data() + std::size_t(i) * sh.vsize;
            std::uint8_t* dst = vd.data() + std::size_t(i) * vsz;
            if (tintDefault) {
                std::memcpy(dst, src, so);
                std::memcpy(dst + so, col, 4);
                std::memcpy(dst + dso, src + so, 12);
            } else {
                std::memcpy(dst, src, sh.vsize);
            }

            float p[3];
            PosOf(src, sh.desc, p);
            if (p[0]<pxa) pxa=p[0];
            if (p[0]>pxb) pxb=p[0];
            if (p[1]<pya) pya=p[1];
            if (p[1]>pyb) pyb=p[1];
            if (p[2]<pza) pza=p[2];
            if (p[2]>pzb) pzb=p[2];

            const std::uint16_t* wh = reinterpret_cast<const std::uint16_t*>(dst + dso);
            const std::uint8_t*  bi = dst + dso + 8;
            float w4[4] = { 0, 0, 0, 0 };
            std::uint8_t b4[4] = { 0, 0, 0, 0 };
            float wSum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                const float w = HalfToFloat(wh[k]);
                if (w > 1e-6f && bi[k] < K) {
                    w4[k] = w;
                    b4[k] = bi[k];
                    wSum += w;
                }
            }
            if (wSum <= 1e-6f) {
                // Nearest bone fallback
                float bestD2 = 1e30f;
                std::uint8_t bestB = 0;
                for (std::size_t jb = 0; jb < K; ++jb) {
                    const float dx = p[0] - pose.bones[jb].bindT[0];
                    const float dy = p[1] - pose.bones[jb].bindT[1];
                    const float dz = p[2] - pose.bones[jb].bindT[2];
                    const float d2 = dx*dx + dy*dy + dz*dz;
                    if (d2 < bestD2) { bestD2 = d2; bestB = std::uint8_t(jb); }
                }
                w4[0] = 1.0f; b4[0] = bestB;
                wSum = 1.0f;
            }
            for (int k = 0; k < 4; ++k) w4[k] /= wSum;
            std::uint16_t whOut[4] = { HalfOf(w4[0]), HalfOf(w4[1]), HalfOf(w4[2]), HalfOf(w4[3]) };
            std::memcpy(dst + dso, whOut, 8);
            std::memcpy(dst + dso + 8, b4, 4);
            for (int k = 0; k < 4; ++k) {
                partWeights[std::size_t(i)*4 + k] = w4[k];
                partIdx[std::size_t(i)*4 + k]     = b4[k];
                if (w4[k] > 1e-6f) {
                    // Merge duplicate bone indices on the same vertex if any. Vertices
                    // are added in order, so this one can only be the bone's last entry.
                    auto& bv = boneVerts[b4[k]];
                    if (!bv.empty() && bv.back().first == std::uint16_t(i)) bv.back().second += w4[k];
                    else bv.emplace_back(std::uint16_t(i), w4[k]);
                }
            }
        }
        const float bc[3] = { (pxa+pxb)*0.5f, (pya+pyb)*0.5f, (pza+pzb)*0.5f };
        const float br = 0.5f * std::sqrt((pxb-pxa)*(pxb-pxa) + (pyb-pya)*(pyb-pya) + (pzb-pza)*(pzb-pza));

        // Prune zero-vertex bones per shape (matches desecratedstormcloak.nif) and remap skin indices
        std::vector<std::size_t> usedBones;
        std::vector<int> globalToLocal(K, -1);
        for (std::size_t jb = 0; jb < K; ++jb) {
            if (!boneVerts[jb].empty()) {
                globalToLocal[jb] = int(usedBones.size());
                usedBones.push_back(jb);
            }
        }
        if (usedBones.empty()) {
            globalToLocal[0] = 0;
            usedBones.push_back(0);
            for (std::uint32_t i = 0; i < nV; ++i) {
                boneVerts[0].emplace_back(std::uint16_t(i), 1.0f);
                partWeights[std::size_t(i)*4] = 1.0f;
                partIdx[std::size_t(i)*4] = 0;
            }
        }
        const std::size_t shapeK = usedBones.size();
        for (std::uint32_t i = 0; i < nV; ++i) {
            std::uint8_t* dst = vd.data() + std::size_t(i) * vsz;
            std::uint8_t* bdst = dst + dso + 8;
            for (int k = 0; k < 4; ++k) {
                const float w = partWeights[std::size_t(i)*4 + k];
                const int lb = (w > 1e-6f && partIdx[std::size_t(i)*4 + k] < K)
                               ? globalToLocal[partIdx[std::size_t(i)*4 + k]] : 0;
                const std::uint8_t mapped = std::uint8_t(lb >= 0 ? lb : 0);
                partIdx[std::size_t(i)*4 + k] = mapped;
                bdst[k] = mapped;
            }
        }

        // BSTriShape (b)
        {
            W w;
            w.i32(shapeStrIdx[s]);
            w.u32(0); w.i32(-1);
            w.avxform(g_noDecals ? 0x400u : 0u);
            w.i32(-1);
            w.f32(bc[0]); w.f32(bc[1]); w.f32(bc[2]); w.f32(br);
            w.i32(b + 1); w.i32(b + 4); w.i32(alphaOf[s]);
            w.u64(desc);
            w.u16(0); w.u16(0);
            w.u32(0); w.u32(0);
            blocks[b] = std::move(w.b);
        }
        // NiSkinInstance (b + 1) -- skeletonRoot = 0 (BSFadeNode root), only bones with nvw > 0
        {
            W w;
            w.i32(b + 2); w.i32(b + 3); w.i32(0);
            w.u32(std::uint32_t(shapeK));
            for (std::size_t jb : usedBones) w.i32(boneNodeBlk[jb]);
            blocks[b + 1] = std::move(w.b);
        }
        // NiSkinData (b + 2)
        {
            W w;
            {   std::size_t n = 36 + 16 + 4 + 1;
                for (std::size_t jb : usedBones) n += 70 + 6 * boneVerts[jb].size();
                w.b.reserve(n); }
            w.ident9(); w.f32(0); w.f32(0); w.f32(0); w.f32(1.0f);
            w.u32(std::uint32_t(shapeK));
            w.u8(1); // hasVertexWeights
            for (std::size_t jb : usedBones) {
                for (int r = 0; r < 9; ++r) w.f32(bm[jb].skinToBoneR[r]);
                w.f32(bm[jb].skinToBoneT[0]);
                w.f32(bm[jb].skinToBoneT[1]);
                w.f32(bm[jb].skinToBoneT[2]);
                w.f32(1.0f);
                w.f32(bm[jb].bsCenter[0]); w.f32(bm[jb].bsCenter[1]); w.f32(bm[jb].bsCenter[2]); w.f32(bm[jb].bsRad);
                const auto& bv = boneVerts[jb];
                w.u16(std::uint16_t(bv.size()));
                {   const std::size_t at = w.b.size();
                    w.b.resize(at + 6 * bv.size());
                    std::uint8_t* o = w.b.data() + at;
                    for (const auto& vw : bv) { std::memcpy(o, &vw.first, 2); std::memcpy(o + 2, &vw.second, 4); o += 6; } }
            }
            blocks[b + 2] = std::move(w.b);
        }
        // NiSkinPartition (b + 3)
        {
            W w;
            w.b.reserve(4 + 4 + 4 + 8 + vd.size() + 10 + 2 * shapeK + 1 + 2 * std::size_t(nV) + 1
                        + partWeights.size() * sizeof(float) + 1 + sh.tris.size() * 2 + 1 + partIdx.size() + 2 + 8
                        + sh.tris.size() * 2);
            w.u32(1);
            w.u32(std::uint32_t(vd.size()));
            w.u32(vsz);
            w.u64(desc);
            w.raw(vd.data(), vd.size());
            w.u16(std::uint16_t(nV)); w.u16(std::uint16_t(nT));
            w.u16(std::uint16_t(shapeK)); w.u16(0); w.u16(4);
            for (std::size_t lb = 0; lb < shapeK; ++lb) w.u16(std::uint16_t(lb));
            w.u8(1);
            w.seq16(nV);
            w.u8(1);
            w.raw(partWeights.data(), partWeights.size() * sizeof(float));
            w.u8(1);
            w.raw(sh.tris.data(), sh.tris.size() * 2);
            w.u8(1);
            w.raw(partIdx.data(), partIdx.size());
            w.u16(0);
            w.u64(desc);
            w.raw(sh.tris.data(), sh.tris.size() * 2);
            blocks[b + 3] = std::move(w.b);
        }
        // BSLightingShaderProperty (b + 4)
        {
            const bool skinTpl = useSkinBlock || useAccSkin;
            const unsigned char* tpl = useFaceGen ? kTplShaderFaceGen
                                     : useHair    ? kTplShaderHair
                                     : skinTpl    ? kTplShaderSkin : kTplShaderDefault;
            const std::size_t len    = useFaceGen ? sizeof(kTplShaderFaceGen)
                                     : useHair    ? sizeof(kTplShaderHair)
                                     : skinTpl    ? sizeof(kTplShaderSkin) : sizeof(kTplShaderDefault);
            std::vector<std::uint8_t> sp(tpl, tpl + len);
            if (useFaceGen || useHair || useAccSkin) {
                std::uint32_t f1 = 0, f2 = 0;
                std::memcpy(&f1, sp.data() + 16, 4);
                std::memcpy(&f2, sp.data() + 20, 4);
                f1 &= ~0x8u;
                f2 &= ~0x20u;
                if (useAccSkin) f1 &= ~(1u << 12);
                std::memcpy(sp.data() + 16, &f1, 4);
                std::memcpy(sp.data() + 20, &f2, 4);
            }
            if (useSkinBlock) {
                std::uint32_t f2 = 0;
                std::memcpy(&f2, sp.data() + 20, 4);
                f2 &= ~0x20u;
                std::memcpy(sp.data() + 20, &f2, 4);
            }
            if (tintDefault || (desc & (std::uint64_t(1) << 49)) != 0) {
                std::uint32_t f2 = 0;
                std::memcpy(&f2, sp.data() + 20, 4);
                f2 |= 0x20u;
                std::memcpy(sp.data() + 20, &f2, 4);
            }
            if (sh.skin && !useSkinBlock) {
                std::uint32_t f1 = 0;
                std::memcpy(&f1, sp.data() + 16, 4);
                f1 |= 1u << 12;
                std::memcpy(sp.data() + 16, &f1, 4);
            }
            if (useSkinBlock && g_haveTint && sp.size() >= 112) {
                std::memcpy(sp.data() + 100, &g_tint[0], 4);
                std::memcpy(sp.data() + 104, &g_tint[1], 4);
                std::memcpy(sp.data() + 108, &g_tint[2], 4);
            }
            if ((useSkinBlock || useAccSkin) && g_uniqSkin && sp.size() >= 32) {
                const float u = float((g_uniqSeq % 1024u) + 1u) * (1.0f / 16777216.0f);
                std::memcpy(sp.data() + 24, &u, 4);
            }
            if ((useHair || useAccSkin) && sp.size() >= 112) {
                std::memcpy(sp.data() + 100, &sh.matTint[0], 4);
                std::memcpy(sp.data() + 104, &sh.matTint[1], 4);
                std::memcpy(sp.data() + 108, &sh.matTint[2], 4);
            }
            const std::int32_t ts = b + 5;
            std::memcpy(sp.data() + 40, &ts, 4);
            blocks[b + 4] = std::move(sp);
        }
        // BSShaderTextureSet (b + 5)
        {
            std::vector<std::string> tx(9);
            for (std::size_t t = 0; t < 9 && t < sh.tex.size(); ++t) tx[t] = sh.tex[t];
            if (useFaceGen) {
                for (std::size_t t = 0; t < 9; ++t) tx[t].clear();
                for (std::size_t t : { 0, 1, 2, 3, 6, 7 }) tx[t] = sh.liveTex[t];
            } else if (sh.face) {
                tx[3].clear(); tx[6].clear();
            }
            W w; w.u32(9);
            for (int t = 0; t < 9; ++t) {
                const std::string& p = tx[std::size_t(t)];
                w.u32(std::uint32_t(p.size())); w.raw(p.data(), p.size());
            }
            blocks[b + 5] = std::move(w.b);
        }
    }

    if (outBones)  *outBones  = int(K);
    if (outJoints) *outJoints = int(K - 1);

    // ---- Serialize NIF 20.2.0.7 u=12/100 ---------------------------------
    W f;
    static const char kMagic[] = "Gamebryo File Format, Version 20.2.0.7\n";
    f.raw(kMagic, sizeof(kMagic) - 1);
    f.u32(0x14020007);
    f.u8(1);
    f.u32(12);
    f.u32(std::uint32_t(nBlocks));
    f.u32(100);
    f.u8(1); f.u8(0);
    f.u8(1); f.u8(0);
    f.u8(1); f.u8(0);
    f.u16(std::uint16_t(sizeof(kTypes)/sizeof(*kTypes)));
    for (const char* t : kTypes) {
        const std::uint32_t n = std::uint32_t(std::strlen(t));
        f.u32(n); f.raw(t, n);
    }
    for (int i = 0; i < nBlocks; ++i) f.u16(tidx[i]);
    for (int i = 0; i < nBlocks; ++i) f.u32(std::uint32_t(blocks[i].size()));
    std::uint32_t maxLen = 0;
    for (const std::string& s : strs) if (s.size() > maxLen) maxLen = std::uint32_t(s.size());
    f.u32(std::uint32_t(strs.size())); f.u32(maxLen);
    for (const std::string& s : strs) { f.u32(std::uint32_t(s.size())); f.raw(s.data(), s.size()); }
    f.u32(0);
    {   std::size_t total = f.b.size() + 8;
        for (int i = 0; i < nBlocks; ++i) total += blocks[i].size();
        f.b.reserve(total); }
    for (int i = 0; i < nBlocks; ++i) f.raw(blocks[i].data(), blocks[i].size());
    f.u32(1); f.i32(0);
    return std::move(f.b);
}

}  // namespace chunknif
