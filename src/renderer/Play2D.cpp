// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// Play2D: see Play2D.h

#include "core/stdafx.h"
#include "Play2D.h"
#include "Export2D.h"
#include "Play2DFormat.h"
#include "ui/live/LiveUI.h"

#include "core/player.h"
#include "renderer/FramesShown.h"
#include "parts/ball.h"
#include "parts/flasher.h"
#include "parts/flipper.h"
#include "parts/gate.h"
#include "parts/spinner.h"
#include "physics/collideex.h"
#include "parts/light.h"
#include "physics/hitflipper.h"
#include "parts/pintable.h"
#include "physics/hitplunger.h"
#include "parts/hittarget.h"
#include "parts/trigger.h"
#include "parts/bumper.h"
#include "parts/plunger.h"
#include "parts/primitive.h"
#include "parts/ramp.h"
#include "parts/rubber.h"
#include "parts/surface.h"
#include "renderer/RenderDevice.h"
#include "renderer/Renderer.h"
#include "renderer/RenderView.h"
#include "renderer/Texture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <nlohmann/json.hpp>

namespace Play2D
{

struct Layer
{
   Texture* tex = nullptr;
   std::shared_ptr<Sampler> sampler;
};

static PinTable* s_table = nullptr;
static int s_state = -1; // -1 not tried, 0 missing, 1 ready
static string s_avvisoFormato; // warning shown once on screen when the package is newer than this player (Play2DFormat.h)
static Layer s_fondo, s_sopra, s_palla;
static float s_soglia = 60.f; // Height (VPU) above which a ball is drawn over the 'sopra' layer
static vector<Layer> s_atlas; // atlas pages (atlas.png, atlas_1.png...), each at most 2048 x 2048
// R16Z_2d (2026-12-06): the veil of the LIVE flashers, done on the IMAGE instead of on a single number. fondo.png and the light
// images of the bake already have the see-through plastics in front of them; a live flasher does not, so its letters come out sharp
// as if they were painted on top of the plastic (owner's phone: the "OG"/"X" printed under the see-through ramp 7 of MIB, veiled in
// VPX). One factor per flasher is not enough (R16Z_2c: the text flasher of MIB covers the whole playfield, so its mean transmission
// came out 0.94 and the letters stayed sharp): one image can lie both under a plastic and outside it. So every live flasher gets,
// ONCE, a veiled copy of the image it is drawn with: each texel is projected where the quad puts it on the playfield, the
// transmission T the bake measured there (velo.bin) multiplies the alpha of the texel, and the low pass draws that copy instead of
// the original. Order of drawing is the one of VPX and is not changed: the lights (baked already veiled) stay under the flashers.
// Nothing is created when no plastic stands over a flasher, and a folder without velo.bin draws exactly as before. Key
// "<flasher>|<image>": the script may give a flasher a different image, which then gets its own copy the first time it is drawn.
// R16Z_2h (2026-12-06): the veil of the LIVE flashers is back to the simple, accepted R16Z_2d form: a veiled copy of the WHOLE image,
// used instead of the original in the low pass (the cutting into bands of R16Z_2e..2g changed the picture and is gone). See the long
// note further down, where the copy is built.
struct VeloImg
{
   std::shared_ptr<BaseTexture> tex; // copy computed by the game (fallback, only when the bake has none)
   Texture* bakeTex = nullptr;       // copy loaded from the bake (velati/<image>.png), as a table image: R16Z_4
   std::shared_ptr<Sampler> sampler;
   int w = 0, h = 0;
};
static std::map<string, std::filesystem::path> s_veloBake; // image name -> veiled copy of the bake (play2d.json "velati"): R16Z_4
static std::map<string, VeloImg> s_veloImgs; // veiled copies, made once, key "<flasher>|<image>"
static std::set<string> s_veloNo;            // copies that cannot be made: not retried every frame
static vector<uint8_t> s_velo;               // velo.bin (1 byte per baked pixel), kept to veil an image the script swaps in later
static int s_veloW = 0, s_veloH = 0;
static size_t s_veloImgsBytes = 0;
static constexpr size_t VELO_MAX_BYTES = 32u << 20; // safety limit for the copies (over it, the flasher stays unveiled and it is logged)
static float s_fitX = 1.f, s_fitY = 1.f;
// Screen layout of the export (play2d.json 'schermo'): embedded backglass / score view as parts (0..1) of the baked screen
static bool s_haveBackglassRect = false, s_haveScoreRect = false;
static float s_backglassRect[4] = {}, s_scoreRect[4] = {};
static void FitVerts(Vertex3D_NoTex2* v, int n)
{
   for (int i = 0; i < n; i++)
   {
      v[i].x *= s_fitX;
      v[i].y *= s_fitY;
   }
}
static float s_bakedW = 1.f, s_bakedH = 1.f; // Pixel size of the baked images (sprite rectangles are given in these pixels)

// One baked frame of a moving part: its state value, where it goes on screen (baked pixels) and where it is in the atlas
struct Frame
{
   float value, x, y, w, h, u0, v0, u1, v1;
   float bx = 0.f, by = 0.f; // ball frames: playfield position where the ball was baked
   // R18D (07/12/2026): bumper poses carry BOTH numbers of the state VPX animates: the ring offset (`anello`) and the skirt
   // tilt in degrees (`gonna_rotx` / `gonna_roty`, m_rotx / m_roty of Bumper::UpdateSkirt). A package baked before R18D has
   // neither field: anello falls back to `value` (which was the ring offset) and the tilt stays 0, i.e. exactly the old
   // behaviour, only without the effects Play2D used to invent on a hit.
   float anello = 0.f, rotx = 0.f, roty = 0.f;
   int page = 0;             // atlas page
   // One sprite moved by the game (D-030): 1 = turned around the pivot (flippers), 2 = squeezed across the axis (spinners,
   // gates). Pivot in baked pixels, screen sense of a growing angle, axis direction, thinnest squeeze seen from above
   int mode = 0;
   float px = 0.f, py = 0.f, sense = 1.f, ax = 1.f, ay = 0.f, smin = 0.02f;
   int posa = 0; // R18H: index of the pose of a registry part (the values of every field are in the part's «campi»)
   // R21A (08/12/2026): a POSE of a part the game registry moves is not in the static prepass, so it is missing from
   // distanza.bin and the ball would be drawn over it. The depth of the pose is baked with its image, on the same
   // rectangle: u16, «profScala» table units per step, 0 = the pose does not cover that pixel, dist = profBase - v*scala.
   // «opacita» is the material opacity of the part: 1 = opaque (the ball is hidden behind it, as behind a part at rest).
   bool haProf = false;
   string profFile;
   float profBase = 0.f, profScala = 0.25f, opacita = 1.f;
   // R20D (07/12/2026): a light image carries the colour pair it was cooked with and the intensity really used, so the
   // game draws the image of the colour the light has NOW and scales by live / cooked (-1 = absent, the behaviour of the
   // packages of before, unchanged).
   // R20D (07/12/2026): the appearance of the ball this image was baked with («tavolo|Palla» = image|decalmode|decal).
   // -1 in decalMode = an older package: no appearance, the frame is chosen by position only, as before.
   string immagine, decal;
   int decalMode = -1;
   // R20D (07/12/2026): the «bagliore» of a light that tinges: a small ADDITIVE sprite with the part of the halo the model of
   // the table cannot give (VPX saturates and blooms near the ball). Its rectangle is in baked pixels, centred on the light.
   bool haBagliore = false;
   int bagPagina = -1;
   float bagU0 = 0.f, bagV0 = 0.f, bagU1 = 1.f, bagV1 = 1.f, bagW = 0.f, bagH = 0.f;
   // R21B (08/12/2026): the glow sprite is PREMULTIPLIED (rgb already times the alpha) and must be drawn with
   // SRCBLEND = DST_ALPHA, DESTBLEND = ONE, so that it adds light only where the table is: the alpha of the target is the
   // shape of the table (fondo.png writes it). Absent in the packages of before: those draw as they always did.
   bool bagPremoltiplicato = false;
   int colore = -1, colorePieno = -1;
   float intensitaCotta = -1.f;
   float k = 0.f, errore = 0.f; // R20D2: coefficient and residual of the halo of a light that tinges (measured in the bake)
   float kr = 0.f, kg = 0.f, kb = 0.f; // R20D4: the same coefficient per channel (red, green, blue)
};
static const Layer& Page(const Frame& f)
{
   static const Layer none;
   return f.page >= 0 && f.page < (int)s_atlas.size() ? s_atlas[f.page] : none;
}
struct SpritePart
{
   IEditable* part;
   string kind;
   vector<Frame> frames; // sorted by value
   // Parts changed by the table script (kinds script / script_rot / script_img, 2026-12-06): property that turns the part,
   // property and names of the images the script gives it, shown/hidden by the script, baked inside a flipper image
   string spinProp, imageProp;
   vector<string> images;
   bool showHide = true, withFlipper = false;
   // R18H (07/12/2026): kind «registro» — the numeric fields the bake took from the game registry (heights, rotations,
   // translations). The game reads the same property live once per frame and draws the pose whose values are the closest,
   // each field measured in its own step (distance on the circle for a turn).
   struct CampoRegistro
   {
      string nome;
      bool angolo = false;
      float passo = 1.f; // distance between two neighbouring poses of this field, in the units of the field
      vector<float> valori; // the value of the field in every pose
   };
   vector<CampoRegistro> campi;
   // R21K (08/12/2026): pose drawn at the previous frame. The closest pose alone makes the picture jump between two
   // neighbouring poses when the live value sits on their boundary (CharizardShake: the script's ±0.05 never becomes 0 in
   // floating point, so the value crosses the boundary for ever and the toy trembles); see ScriptPartFrame.
   mutable int posaDisegnata = -1;
   // R20D (07/12/2026): a light that the table script MOVES is baked where it stands in the .vpx and its rectangle is
   // translated to the live position with the camera of the bake (rif = the centre and the halo height used in the bake),
   // so the halo follows the ball. Only the perspective of the translation is approximated.
   bool mobile = false;
   float rifX = 0.f, rifY = 0.f, rifZ = 0.f;
   // R20D2 (07/12/2026): a light that TINGES (bulb light with modulate_vs_add >= 0.5) multiplies the table instead of adding
   // light: its baked image holds the table it was baked on, so the game rebuilds the halo with «fondo» + the formula of VPX
   // (mask in the alpha channel, computed once from falloff / power / halo height) and the coefficient k measured in the bake.
   bool tinge = false;
   float falloff = 0.f, falloffPower = 0.f, modula = 1.f;
};
static vector<SpritePart> s_parts;
// R21A (08/12/2026): the depth maps of the POSES of the parts the game registry moves. They are read the first time the
// ball needs them and kept in a small cache (a phone cannot hold the depth of every pose of every part: a pose is needed
// only while the game draws it). A package without them (every package before R21A) simply has no pose to hide the ball.
static string s_profFolder;
static std::map<string, vector<uint16_t>> s_profCache;
static vector<string> s_profOrder;
static const Frame* ScriptPartFrame(const SpritePart& sp); // defined below, with the drawing of the script parts
// R21O (08/12/2026): image of a part the script moves in X / Y / Z, translated (and scaled) to the live position
static bool DrawMovedFrame(RenderDevice* rd, const SpritePart& sp, const Frame& f);

static const uint16_t* PoseDepth(const string& file, const int n)
{
   if (file.empty() || n <= 0)
      return nullptr;
   auto it = s_profCache.find(file);
   if (it != s_profCache.end())
      return it->second.empty() ? nullptr : it->second.data();
   vector<uint16_t> v;
   if (FILE* const f = fopen(PathToUTF8(std::filesystem::path(s_profFolder) / file).c_str(), "rb"))
   {
      v.resize((size_t)n);
      if (fread(v.data(), 2, v.size(), f) != v.size())
         v.clear();
      fclose(f);
   }
   if (v.empty())
      PLOGW << "Play2D: depth of pose '" << file << "' not readable, the ball is not put behind that pose";
   while (s_profCache.size() >= 8 && !s_profOrder.empty())
   {
      s_profCache.erase(s_profOrder.front());
      s_profOrder.erase(s_profOrder.begin());
   }
   s_profOrder.push_back(file);
   vector<uint16_t>& slot = s_profCache[file];
   slot = std::move(v);
   return slot.empty() ? nullptr : slot.data();
}
static int s_litCount = 0, s_logFrame = 0;
// R21B (08/12/2026): PROOF REGISTER of Play2D («Play2D DIAG»), off by default ([Player] Play2DDiagnostica = 1, read once
// at load in IsReady). Every value below is filled by DrawLightsPass itself, at the very moment it decides and draws, so
// the register states what was REALLY drawn and cannot diverge from the drawing (it is not a second copy of the formulas).
// With the switch off, each light costs a single test on a boolean per frame and nothing is written to the log.
struct DiagLuce
{
   string nome;
   float stato = 0.f;   // m_inPlayState: the state the table script writes with .state
   int colore = -1;     // live colour as the Light holds it (OLE_COLOR, 0x00BBGGRR)
   float intensita = 0.f, full = 0.f, f = 0.f;
   int coloreFoto = -1; // colour of the baked image the bake chose for this light now
   bool haBagliore = false;
   int bagW = 0, bagH = 0;
   bool disegnata = false;
   double px = -1.0, py = -1.0; // where the glow was put, in baked pixels
};
static bool s_diag = false;
static vector<DiagLuce> s_diagLuci;
static void Play2DDiag();
static bool s_alphaOutput = false;
static Ball* s_pallaProva = nullptr; // R20D (TEST): the ball of the photo, so the proof draws the glow around IT // R20D2: does the target the game draws into have an alpha channel (measured, see DrawLightsPass)
// R20D5 (07/12/2026): the alone proof takes «colour[,intensity]». The intensity is the one the GAME has (MIB: 12), not the one
// of the .vpx (20): with 20 the 3D photo saturates and the comparison measures nothing. Without the comma: as before.
static int ProvaAloneColore()
{
   static int c = -1;
   if (c < 0)
   {
      const char* const v = std::getenv("PLAY2D_PROVA_ALONE");
      c = v ? std::atoi(v) : 0;
   }
   return c;
}
static float ProvaAloneIntensita()
{
   static float i = -1.f;
   if (i < 0.f)
   {
      i = 0.f;
      if (const char* const v = std::getenv("PLAY2D_PROVA_ALONE"))
         if (const char* const c = strchr(v, ','))
            i = (float)atof(c + 1);
   }
   return i;
}
// VPX sorts the draw commands of a pass: ours are all 'transparent' with a decreasing depth, which keeps the submission order
static float s_order = 0.f;
static float NextDepth() { return s_order -= 1.f; }
// ---------------------------------------------------------------------------------------------------------------
// Measurement tool (R16K), off unless PLAY2D_MISURA=<file> is set: then every frame is measured and a line goes to
// that file every 60 frames, plus a summary at the end of the play. Measured per frame:
//  - the pixels drawn: the sum of the areas of the quads submitted on screen, per kind (fondo, luce, luce_alone,
//    flasher, flasher_alone, pezzi, palle, sopra). A quad cut by the border of the screen counts only what shows.
//    The cover patch of a ball counts as 'palle' (it exists only because of a ball); the FPS digits (a debug overlay
//    of plain quads, only with the ShowFPS setting) are not counted.
//  - the CPU time of Play2D::Render (and, inside it, of UpdateGameLogic) and the time between frames (FPS).
// At the end: pixels per frame / pixels of the screen = overdraw, per kind, with and without the halos of the lights.
enum MisuraTipo { MT_FONDO, MT_LUCE, MT_LUCE_ALONE, MT_FLASHER, MT_FLASHER_ALONE, MT_PEZZI, MT_PALLE, MT_SOPRA, MT_TOT };
static const char* const s_mtName[MT_TOT] = { "fondo", "luce", "luce_alone", "flasher", "flasher_alone", "pezzi", "palle", "sopra" };

// Area (in clip space, 0..4 = nothing..whole screen) of a quad after clipping it to the screen border.
// All our quads are submitted as a triangle strip v0 v1 v2 v3 whose outline is v0 v1 v3 v2 (TR, TL, BL, BR).
static double ClipArea(const Vertex3D_NoTex2* v)
{
   double xs[8] = { v[0].x, v[1].x, v[3].x, v[2].x }, ys[8] = { v[0].y, v[1].y, v[3].y, v[2].y };
   int n = 4;
   for (int pass = 0; pass < 4 && n >= 3; pass++)
   {
      const int axis = pass / 2;                              // 0 = x, 1 = y
      const double lim = (pass % 2) == 0 ? -1.0 : 1.0;         // clip space is [-1, 1]
      const bool keepGreater = (pass % 2) == 0;
      double ox[8], oy[8];
      int m = 0;
      for (int i = 0; i < n; i++)
      {
         const int j = (i + 1) % n;
         const double a = axis == 0 ? xs[i] : ys[i], b = axis == 0 ? xs[j] : ys[j];
         const bool ina = keepGreater ? a >= lim : a <= lim, inb = keepGreater ? b >= lim : b <= lim;
         if (ina)
         {
            ox[m] = xs[i];
            oy[m] = ys[i];
            m++;
         }
         if (ina != inb)
         {
            const double d = b - a;
            if (fabs(d) > 1e-12)
            {
               const double t = (lim - a) / d;
               ox[m] = xs[i] + (xs[j] - xs[i]) * t;
               oy[m] = ys[i] + (ys[j] - ys[i]) * t;
               m++;
            }
         }
      }
      for (int i = 0; i < m; i++)
      {
         xs[i] = ox[i];
         ys[i] = oy[i];
      }
      n = m;
   }
   double area = 0.0;
   for (int i = 0; i < n; i++)
   {
      const int j = (i + 1) % n;
      area += xs[i] * ys[j] - xs[j] * ys[i];
   }
   return fabs(area) * 0.5;
}

struct Misura
{
   bool on = false, tried = false;
   FILE* out = nullptr;
   int w = 0, h = 0; // pixels of the screen drawn to this frame
   double px[MT_TOT] = {}, quads[MT_TOT] = {};                              // this frame
   double accPx[MT_TOT] = {}, maxPx[MT_TOT] = {}, accQuads[MT_TOT] = {};    // current 60-frame block
   double accRender = 0, maxRender = 0, accLogic = 0, maxLogic = 0;         // ms
   int frames = 0;                                                         // frames in the block
   int block = 0;
   double accFps = 0, minFps = 0;
   std::chrono::steady_clock::time_point blockStart, playStart;
   long long totFrames = 0;
   double totPx[MT_TOT] = {}, totMaxPx[MT_TOT] = {}, totQuads[MT_TOT] = {};
   double totRender = 0, totLogic = 0, totMaxRender = 0;
   long long totScreen = 0; // sum of w * h over all the frames
};
static Misura s_mis;

static void MisuraStart()
{
   if (s_mis.tried)
      return;
   s_mis.tried = true;
   const char* const path = std::getenv("PLAY2D_MISURA");
   if (!path || !*path)
      return; // off: nothing is done from here on
   s_mis.out = fopen(path, "w");
   if (!s_mis.out)
   {
      PLOGE << "Play2D: cannot write the measurement file " << path;
      return;
   }
   s_mis.on = true;
   s_mis.playStart = std::chrono::steady_clock::now();
   fprintf(s_mis.out, "# Play2D measurement (PLAY2D_MISURA): pixels drawn per frame and CPU time of Play2D::Render\n");
   fprintf(s_mis.out, "# kinds: fondo luce luce_alone flasher flasher_alone pezzi palle sopra\n");
   fprintf(s_mis.out, "# overdraw = pixels drawn / pixels of the screen (the playfield window)\n");
   fflush(s_mis.out);
}

// One quad of a kind, in clip space and already fitted to the screen (i.e. as it is submitted)
static void MisuraQuad(const int kind, const Vertex3D_NoTex2* v)
{
   if (!s_mis.on)
      return;
   const double a = ClipArea(v);
   if (a <= 0.0)
      return;
   s_mis.px[kind] += a * 0.25 * (double)s_mis.w * (double)s_mis.h;
   s_mis.quads[kind] += 1.0;
}

static void MisuraStampaTotale(const char* const titolo, const double elapsed); // below

static void MisuraBlocco(const std::chrono::steady_clock::time_point& now)
{
   const double n = (double)s_mis.frames;
   const double screen = (double)s_mis.w * (double)s_mis.h;
   const double el = std::chrono::duration<double>(now - s_mis.blockStart).count();
   const double fps = el > 0.0 ? n / el : 0.0;
   s_mis.block++;
   fprintf(s_mis.out, "\nblocco %d: fotogrammi %lld-%lld, schermo %dx%d = %.0f px, fps %.1f\n", s_mis.block, s_mis.totFrames - s_mis.frames,
      s_mis.totFrames - 1, s_mis.w, s_mis.h, screen, fps);
   double tot = 0, totMax = 0;
   fprintf(s_mis.out, "  px/fo    ");
   for (int k = 0; k < MT_TOT; k++)
   {
      fprintf(s_mis.out, " %s %.0f", s_mtName[k], s_mis.accPx[k] / n);
      tot += s_mis.accPx[k] / n;
   }
   for (int k = 0; k < MT_TOT; k++)
      totMax += s_mis.maxPx[k];
   fprintf(s_mis.out, "  | totale %.0f (overdraw %.2f)\n", tot, screen > 0.0 ? tot / screen : 0.0);
   fprintf(s_mis.out, "  px/fo max");
   for (int k = 0; k < MT_TOT; k++)
      fprintf(s_mis.out, " %s %.0f", s_mtName[k], s_mis.maxPx[k]);
   fprintf(s_mis.out, "  | totale %.0f (overdraw %.2f)\n", totMax, screen > 0.0 ? totMax / screen : 0.0);
   fprintf(s_mis.out, "  quadri/fo");
   for (int k = 0; k < MT_TOT; k++)
      fprintf(s_mis.out, " %s %.1f", s_mtName[k], s_mis.accQuads[k] / n);
   fprintf(s_mis.out, "\n  cpu ms   render %.2f (max %.2f)  logica %.2f (max %.2f)\n", s_mis.accRender / n, s_mis.maxRender, s_mis.accLogic / n,
      s_mis.maxLogic);
   fflush(s_mis.out);
   MisuraStampaTotale("RIASSUNTO AGGIORNATO", std::chrono::duration<double>(now - s_mis.playStart).count());
   memset(s_mis.accPx, 0, sizeof(s_mis.accPx));
   memset(s_mis.maxPx, 0, sizeof(s_mis.maxPx));
   memset(s_mis.accQuads, 0, sizeof(s_mis.accQuads));
   s_mis.accRender = s_mis.maxRender = s_mis.accLogic = s_mis.maxLogic = 0.0;
   s_mis.frames = 0;
   s_mis.blockStart = now;
}

// Start of a frame: the screen size of this frame, for the conversion clip space -> pixels
static void MisuraInizioFotogramma(const RenderTarget* out)
{
   if (!s_mis.on)
      return;
   s_mis.w = out->GetWidth();
   s_mis.h = out->GetHeight();
}

static void MisuraFineFotogramma(const std::chrono::steady_clock::time_point& t_in, const double msRender, const double msLogic)
{
   if (!s_mis.on)
      return;
   if (s_mis.frames == 0)
      s_mis.blockStart = t_in;
   s_mis.frames++;
   s_mis.totFrames++;
   s_mis.totScreen += (long long)s_mis.w * (long long)s_mis.h;
   s_mis.accRender += msRender;
   s_mis.maxRender = std::max(s_mis.maxRender, msRender);
   s_mis.accLogic += msLogic;
   s_mis.maxLogic = std::max(s_mis.maxLogic, msLogic);
   s_mis.totRender += msRender;
   s_mis.totLogic += msLogic;
   s_mis.totMaxRender = std::max(s_mis.totMaxRender, msRender);
   for (int k = 0; k < MT_TOT; k++)
   {
      s_mis.accPx[k] += s_mis.px[k];
      s_mis.maxPx[k] = std::max(s_mis.maxPx[k], s_mis.px[k]);
      s_mis.accQuads[k] += s_mis.quads[k];
      s_mis.totPx[k] += s_mis.px[k];
      s_mis.totMaxPx[k] = std::max(s_mis.totMaxPx[k], s_mis.px[k]);
      s_mis.totQuads[k] += s_mis.quads[k];
      s_mis.px[k] = 0.0;
      s_mis.quads[k] = 0.0;
   }
   if (s_mis.frames >= 60)
      MisuraBlocco(std::chrono::steady_clock::now());
}

// Cumulative summary of the play so far: written after every block (so a play killed by a timeout still leaves its
// numbers) and once more at the end
static void MisuraStampaTotale(const char* const titolo, const double elapsed)
{
   const double fo = (double)std::max(1LL, s_mis.totFrames);
   const double screen = (double)s_mis.totScreen / fo;
   fprintf(s_mis.out, "\n== %s: %lld fotogrammi, %.1f s, fps %.1f, schermo medio %.0f px ==\n", titolo, s_mis.totFrames, elapsed,
      elapsed > 0.0 ? fo / elapsed : 0.0, screen);
   fprintf(s_mis.out, "tipo            px/fo medio  px/fo maximo  %% del totale  overdraw  quadri/fo\n");
   double tot = 0, totMax = 0, aloni = 0, aloniMax = 0, quads = 0;
   for (int k = 0; k < MT_TOT; k++)
   {
      tot += s_mis.totPx[k] / fo;
      totMax += s_mis.totMaxPx[k];
      quads += s_mis.totQuads[k] / fo;
      if (k == MT_LUCE_ALONE || k == MT_FLASHER_ALONE)
      {
         aloni += s_mis.totPx[k] / fo;
         aloniMax += s_mis.totMaxPx[k];
      }
   }
   for (int k = 0; k < MT_TOT; k++)
   {
      const double avg = s_mis.totPx[k] / fo;
      fprintf(s_mis.out, "%-14s %12.0f %12.0f %13.1f %9.2f %10.1f\n", s_mtName[k], avg, s_mis.totMaxPx[k], tot > 0.0 ? 100.0 * avg / tot : 0.0,
         screen > 0.0 ? avg / screen : 0.0, s_mis.totQuads[k] / fo);
   }
   fprintf(s_mis.out, "%-14s %12.0f %12.0f %13.1f %9.2f %10.1f\n", "TOTALE", tot, totMax, 100.0, screen > 0.0 ? tot / screen : 0.0, quads);
   // the same without the halo of the lights and of the flashers: how much the halos weigh
   fprintf(s_mis.out, "%-14s %12.0f %12.0f %13.1f %9.2f\n", "senza aloni", tot - aloni, totMax - aloniMax,
      tot > 0.0 ? 100.0 * (tot - aloni) / tot : 0.0, screen > 0.0 ? (tot - aloni) / screen : 0.0);
   fprintf(s_mis.out, "%-14s %12.0f %12.0f %13.1f %9.2f   (quota del disegnato totale)\n", "aloni", aloni, aloniMax,
      tot > 0.0 ? 100.0 * aloni / tot : 0.0, screen > 0.0 ? aloni / screen : 0.0);
   fprintf(s_mis.out, "cpu: render medio %.2f ms, massimo %.2f ms; logica media %.2f ms\n", s_mis.totRender / fo, s_mis.totMaxRender,
      s_mis.totLogic / fo);
   fflush(s_mis.out);
}

// Summary at the end of the play (called from Release)
static void MisuraRiassunto()
{
   if (!s_mis.on || !s_mis.out)
      return;
   const auto now = std::chrono::steady_clock::now();
   const double el = std::chrono::duration<double>(now - s_mis.playStart).count();
   if (s_mis.frames > 0)
      MisuraBlocco(now);
   MisuraStampaTotale("RIASSUNTO FINALE", el);
   fclose(s_mis.out);
   s_mis.out = nullptr;
   s_mis.on = false;
}

// Ball cover: where the static table is in front of a ball, a small patch of the table is drawn over it. Exact per pixel
// (baked distance of the table from the camera vs ray / sphere hit), computed on the CPU only in the ball rectangle.
static vector<float> s_dist;                  // distanza.bin: distance of each baked pixel from the camera (rows from the top)
// Transparency map (2026-12-03 bake, used by the game since 2026-12-06): distance of the opaque surfaces only and how much
// of a ball between them and a see-through part shows (1..254 = (1 - opacity) * 254, 255 = nothing in front, 0 = hidden)
static vector<float> s_distOpaque;
static vector<uint8_t> s_trasp;
// R16X (2026-12-06): the BALL images in main memory. The ball is no longer drawn whole and then covered by a patch of the
// static table: only the part of it that is in front of nothing is drawn (DrawBallMasked), so its own pixels are needed on the
// CPU. One copy per atlas page used by the frames of the 'palla' part (those pages only: memory of the device) plus palla.png
// for the plain ball (bake without the 'palla' part, PLAY2D_PALLA_SEMPLICE test).
struct BallImage
{
   std::shared_ptr<BaseTexture> tex; // RGBA8 copy in main memory
   int w = 0, h = 0;
   const uint8_t* px = nullptr;
};
static std::map<int, BallImage> s_ballPages; // atlas page -> its pixels
static BallImage s_ballSimple;              // palla.png
// R17H (07/12/2026): colour of the plastic V = C0 - t·T, baked for the pixels where a see-through part is in front of the
// opaque top (two 8-bit images, positive and negative part). DrawBallMasked draws the ball under a see-through part OPAQUE
// (alpha of the ball image, not multiplied by t) with the colour t·B + V, which is what VPX draws: t·B + (1 - t)·P.
static BallImage s_plasticaPiu, s_plasticaMeno;
// Camera of the bake and inverse view-projection kept in DOUBLE precision (R16U, 2026-12-06): the camera sits ~1.4e5 units
// from the table and z_vicino can be 0, so the w of an unprojected pixel (q[3] below) is ~1e-5 and q[0]/q[3] is of the order
// of 1e5..1e10. In single precision the relative error of such a quotient (~1e-7) is an absolute error of tens of units on
// the far point of the ray, so the direction comes out wrong: the ball disc found per pixel collapsed (1985 px in double,
// 2..425 px in float) and the ball stayed uncovered under low parts (the apron). The baking camera is fixed, so its numbers
// are read as doubles once and the cost is a few floating point operations per pixel.
static double s_cam[3] = { 0.0, 0.0, 0.0 }, s_invVP[16] = {}, s_zNear = -1.0;
static double s_vp[16] = {}; // camera of the baking (view * projection): balls are placed with it, so they always match the baked images
static bool s_haveVP = false;
// R17B (07/12/2026): the photo test of the ball under the see-through parts toggles
// the ball veiling WITHIN one run (C1,C0,O1,O0), so the four photos share the same
// table state. PLAY2D_TRASP_NASCOSTA is only the initial value for the old two-run mode.
static bool s_fotoTraspNascosta = std::getenv("PLAY2D_TRASP_NASCOSTA") != nullptr;

static bool Invert4(const double* m, double* inv)
{
   double a[4][8];
   for (int i = 0; i < 4; i++)
      for (int j = 0; j < 8; j++)
         a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
   for (int c = 0; c < 4; c++)
   {
      int piv = c;
      for (int r = c + 1; r < 4; r++)
         if (fabs(a[r][c]) > fabs(a[piv][c]))
            piv = r;
      if (fabs(a[piv][c]) < 1e-12)
         return false;
      std::swap(a[c], a[piv]);
      const double d = a[c][c];
      for (double& v : a[c])
         v /= d;
      for (int r = 0; r < 4; r++)
         if (r != c)
         {
            const double f = a[r][c];
            for (int j = 0; j < 8; j++)
               a[r][j] -= f * a[c][j];
         }
   }
   for (int i = 0; i < 4; i++)
      for (int j = 0; j < 4; j++)
         inv[i * 4 + j] = a[i][j + 4];
   return true;
}

// Ball center and horizontal radius on screen (clip space), with the baking camera when known (else the live one)
static void ProjectBall(const ModelViewProj& mvp, const vec3& p, float r, float& cx, float& cy, float& rx)
{
   if (s_haveVP)
   {
      auto proj = [](double x, double y, double z, double& ox, double& oy)
      {
         double q[4];
         for (int k = 0; k < 4; k++)
            q[k] = x * s_vp[k] + y * s_vp[4 + k] + z * s_vp[8 + k] + s_vp[12 + k];
         ox = q[0] / q[3];
         oy = q[1] / q[3];
      };
      double x, y, ex, ey;
      proj(p.x, p.y, p.z, x, y);
      proj(p.x + r, p.y, p.z, ex, ey);
      cx = (float)x;
      cy = (float)y;
      rx = (float)fabs(ex - x);
      return;
   }
   Vertex3Ds c(p.x, p.y, p.z), e(p.x + r, p.y, p.z);
   mvp.GetModelViewProj(0).MultiplyVector(c);
   mvp.GetModelViewProj(0).MultiplyVector(e);
   cx = c.x;
   cy = c.y;
   rx = fabsf(e.x - c.x);
}
static constexpr int PATCH = 128;
// The GPU reads a texture update straight from the texture memory (no copy) while the next frame is already being
// prepared: rewriting the same memory every frame showed, at high speed, the patch of the NEXT ball position over the
// current one (ball visible where it should be hidden). Each ball has a ring of patches, one per frame in flight
constexpr int COVER_RING = 4;
static unsigned int s_coverFrame = 0;
struct Cover
{
   std::shared_ptr<BaseTexture> tex[COVER_RING];
   vector<uint8_t> pixels;
};
static vector<Cover> s_covers; // one per ball (draws are recorded, so each ball needs its own texture)
static vector<Flasher*> s_flashers; // Drawn live: textured quads with the image the script gives them (DMD digits, flasher effects)
// Baked flashers (R16J, 2026-12-06): name -> indexes in s_parts of its nucleus ('flasher') and halo ('flasher_alone').
// The nucleus is drawn 'over' the table (SRC_ALPHA / INVSRC_ALPHA) with alpha x f, so at f = 1 it is exactly the image VPX
// drew in the bake (a decal that darkens the table included); the halo is added on top, as for the lights.
static std::map<string, std::pair<int, int>> s_flaCotti;
static int s_flaCottiN = 0, s_flaViviN = 0, s_flaScriptN = 0; // how many flashers are drawn baked / live / skipped (log)
// R16T, 2026-12-06: flashers that the table script shows / hides are baked as parts of the script ('script', 'script_rot',
// 'script_img'): the game draws them in their live state, so drawing them again here (baked flasher or live quad) made the
// double image R16J was chasing. Name -> a part of the script with that name is in the package.
static std::set<string> s_scriptCotti;

static void LoadLayer(Layer& l, const std::filesystem::path& p)
{
   if (!std::filesystem::exists(p))
      return;
   l.tex = Texture::CreateFromFile(p);
   if (l.tex)
      l.sampler = g_pplayer->m_renderer->m_renderDevice->m_texMan.LoadTexture(l.tex, true /* keep the baked 8 bits values as they are */);
   PLOGI << "Play2D: loaded " << PathToUTF8(p) << (l.sampler ? "" : " (FAILED)");
}

// R16X (2026-12-06): an image of the package in main memory as RGBA8 (BaseTexture::CreateFromFile, then Convert
// when the file is not 8 bit RGBA). False when the file is missing or cannot be read.
static bool LoadCpuImage(const std::filesystem::path& p, BallImage& out)
{
   out = BallImage();
   std::shared_ptr<BaseTexture> t = BaseTexture::CreateFromFile(p);
   if (t && t->m_format != BaseTexture::SRGBA && t->m_format != BaseTexture::RGBA)
      t = t->Convert(BaseTexture::SRGBA);
   if (!t || (t->m_format != BaseTexture::SRGBA && t->m_format != BaseTexture::RGBA) || !t->datac())
   {
      PLOGE << "Play2D: " << PathToUTF8(p) << " not readable in main memory";
      return false;
   }
   out.tex = t;
   out.w = (int)t->width();
   out.h = (int)t->height();
   out.px = static_cast<const uint8_t*>(t->datac());
   return out.w > 0 && out.h > 0;
}

// R16Z_2d (2026-12-06): the veil of the LIVE flashers, built once when the baked folder is loaded. velo.bin has one byte per baked
// pixel: 254 x the transmission of the see-through plastics in front of the playfield, as the bake measured it (R16Z_1), 255 where
// nothing stands in front and 0 where something is covered and not known. The file is kept in memory (2 MB for MIB) so that an image
// the script gives a flasher later can still be veiled; what costs is the copies of the images, and each of them is made once.


// Transmission of the plastic in front of a baked pixel: 1 where nothing stands in front (255) and where it is not known (0), else the
// transmission the bake measured (velo / 254).
static inline float VeloT(const int x, const int y)
{
   if (s_velo.empty() || x < 0 || y < 0 || x >= s_veloW || y >= s_veloH)
      return 1.f;
   const uint8_t v = s_velo[(size_t)y * (size_t)s_veloW + (size_t)x];
   return (v == 0 || v >= 254) ? 1.f : (float)v / 254.f;
}

// The four corners of a flasher in baked pixels (camera of the bake, the very matrix DrawFlashers uses) with their texture coordinates
static bool FlasherCornersBaked(const Flasher* const fl, float (&px)[4], float (&py)[4], float (&tu)[4], float (&tv)[4])
{
   if (!s_haveVP || !(s_bakedW > 1.f) || !(s_bakedH > 1.f))
      return false;
   Vertex3D_NoTex2 q[4];
   if (!fl->GetPlay2DQuad(q))
      return false;
   for (int k = 0; k < 4; k++)
   {
      double c[4];
      for (int m = 0; m < 4; m++)
         c[m] = q[k].x * s_vp[m] + q[k].y * s_vp[4 + m] + q[k].z * s_vp[8 + m] + s_vp[12 + m];
      if (fabs(c[3]) < 1e-12)
         return false;
      px[k] = ((float)(c[0] / c[3]) + 1.f) * 0.5f * s_bakedW;
      py[k] = (1.f - (float)(c[1] / c[3])) * 0.5f * s_bakedH;
      tu[k] = q[k].tu;
      tv[k] = q[k].tv;
   }
   return true;
}

static double Det3(const double* const m)
{
   return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
}

// Least squares fit of the affine map texel (u,v) -> baked pixels (x,y) on the four corners of the flasher (R16Z_2d). The uv of a flasher
// is a linear function of its own points, so this is the map the GPU applies to the image: the veil lands exactly where the flasher draws.
// m = {a, b, c, A, B, C} with x = a u + b v + c and y = A u + B v + C.
static bool FitAffineUV(const float (&px)[4], const float (&py)[4], const float (&tu)[4], const float (&tv)[4], double (&m)[6])
{
   double Suu = 0, Suv = 0, Svv = 0, Su = 0, Sv = 0, Sux = 0, Svx = 0, Sx = 0, Suy = 0, Svy = 0, Sy = 0;
   for (int k = 0; k < 4; k++)
   {
      const double u = tu[k], v = tv[k];
      Suu += u * u;
      Suv += u * v;
      Svv += v * v;
      Su += u;
      Sv += v;
      Sux += u * px[k];
      Svx += v * px[k];
      Sx += px[k];
      Suy += u * py[k];
      Svy += v * py[k];
      Sy += py[k];
   }
   const double M[9] = { Suu, Suv, Su, Suv, Svv, Sv, Su, Sv, 4.0 };
   const double d = Det3(M);
   if (fabs(d) < 1e-9)
      return false; // the four corners have no area on screen: no copy
   const double Cx0[9] = { Sux, Suv, Su, Svx, Svv, Sv, Sx, Sv, 4.0 };
   const double Cx1[9] = { Suu, Sux, Su, Suv, Svx, Sv, Su, Sx, 4.0 };
   const double Cx2[9] = { Suu, Suv, Sux, Suv, Svv, Svx, Su, Sv, Sx };
   const double Cy0[9] = { Suy, Suv, Su, Svy, Svv, Sv, Sy, Sv, 4.0 };
   const double Cy1[9] = { Suu, Suy, Su, Suv, Svy, Sv, Su, Sy, 4.0 };
   const double Cy2[9] = { Suu, Suv, Suy, Suv, Svv, Svy, Su, Sv, Sy };
   m[0] = Det3(Cx0) / d;
   m[1] = Det3(Cx1) / d;
   m[2] = Det3(Cx2) / d;
   m[3] = Det3(Cy0) / d;
   m[4] = Det3(Cy1) / d;
   m[5] = Det3(Cy2) / d;
   return true;
}

// R16Z_2d (2026-12-06): the veiled copy of the whole image a live flasher is drawn with, made the first time it is needed and then reused.
// Every texel goes where the quad puts it on the playfield; the transmission of the plastic there multiplies its alpha, and for an
// additive flasher (SRC_ALPHA / ONE, see DrawFlashers) also its colour, since there the contribution is colour x alpha. False when no
// copy can be made (image not readable in main memory, budget exhausted, no camera of the bake): the original is drawn then.
static bool VeloFlasherImage(RenderDevice* const rd, const Flasher* const fl, Texture* const img, const bool addBlend, const char* const quando)
{
   const string key = fl->GetName() + '|' + img->GetName();
   if (s_veloImgs.find(key) != s_veloImgs.end())
      return true;
   if (s_veloNo.count(key))
      return false;
   // R16Z_4 (07/12/2026): the bake already prepared the veiled copy of this image and wrote it in the folder (velati/<image>.png). It is
   // loaded with the SAME loader the table images use (Texture::CreateFromFile + TextureManager::LoadBitmapCC with allowCompression +
   // AddPendingUpload, exactly the road of core/player.cpp when the table is loaded): on Android that means the same texture compression
   // (ASTC) and the same disk cache, so the copy costs what the original image costs instead of 28.8 MB of plain RGBA.
   if (const auto itb = s_veloBake.find(img->GetName()); itb != s_veloBake.end())
   {
      // The bitmap is asked to the texture manager with allowCompression = TRUE, which is the road of core/player.cpp when the table is
      // loaded: on Android the image goes through the TextureCompressor (ASTC) and its disk cache, so the copy costs on the GPU what the
      // original image costs. The sampler is then built on that bitmap directly: handing the bitmap over with AddPendingUpload and asking
      // LoadTexture changed the picture by a hair (measured on the PC: 245 pixels over 30, media 0.13 against the accepted R16Z_2h), while
      // this way the photos are identical to the accepted ones. On the PC there is no compressor, so the bitmap is simply the decoded PNG.
      Texture* const vt = Texture::CreateFromFile(itb->second);
      if (vt)
      {
         const std::shared_ptr<const BaseTexture> bmp = rd->m_texMan.LoadBitmapCC(vt, false, true /* allowCompression */, []() { return false; });
         if (bmp && bmp->width() > 0 && bmp->height() > 0)
         {
            VeloImg vi;
            vi.bakeTex = vt;
            vi.w = (int)bmp->width();
            vi.h = (int)bmp->height();
            vi.sampler = std::make_shared<Sampler>(rd, vt->GetName(), bmp, true /* keep the baked 8 bits values as they are */);
            if (vi.sampler)
            {
               s_veloImgs.emplace(key, std::move(vi));
               PLOGI << "Play2D: veiled copy of image " << img->GetName() << " for flasher " << fl->GetName() << " loaded from the bake ("
                     << PathToUTF8(itb->second) << ", " << (int)bmp->width() << 'x' << (int)bmp->height() << ", " << bmp->m_format << ')';
               return true;
            }
            vi.bakeTex = nullptr;
         }
         delete vt; // could not be loaded: the copy is computed here, as before
      }
      PLOGW << "Play2D: veiled copy " << PathToUTF8(itb->second) << " not loadable, it is computed at load instead";
   }
   float px[4], py[4], tu[4], tv[4];
   double m[6];
   if (!FlasherCornersBaked(fl, px, py, tu, tv) || !FitAffineUV(px, py, tu, tv, m))
   {
      s_veloNo.insert(key);
      return false;
   }
   const std::shared_ptr<const BaseTexture> src = img->GetRawBitmap(false, 0);
   if (!src || (src->m_format != BaseTexture::SRGBA && src->m_format != BaseTexture::RGBA) || !src->datac())
   {
      PLOGW << "Play2D: image " << img->GetName() << " of flasher " << fl->GetName() << " not readable in main memory: drawn unveiled";
      s_veloNo.insert(key);
      return false;
   }
   const int w = (int)src->width(), h = (int)src->height();
   const size_t bytes = (size_t)std::max(w, 0) * (size_t)std::max(h, 0) * 4;
   if (w <= 0 || h <= 0 || s_veloImgsBytes + bytes > VELO_MAX_BYTES)
   {
      PLOGW << "Play2D: flasher " << fl->GetName() << " stays unveiled (copy " << w << 'x' << h << ", the veiled copies already take "
            << (double)s_veloImgsBytes / 1048576.0 << " MB of " << (double)VELO_MAX_BYTES / 1048576.0 << " MB)";
      s_veloNo.insert(key);
      return false;
   }
   const uint8_t* const sp = static_cast<const uint8_t*>(src->datac());
   vector<uint8_t> out(bytes);
   memcpy(out.data(), sp, bytes);
   int velati = 0;
   for (int j = 0; j < h; j++)
      for (int i = 0; i < w; i++)
      {
         uint8_t* const o = out.data() + ((size_t)j * (size_t)w + (size_t)i) * 4;
         if (o[3] == 0)
            continue; // nothing of the flasher here: no need to veil it
         const double u = ((double)i + 0.5) / (double)w, v = ((double)j + 0.5) / (double)h;
         const float T = VeloT((int)floor(m[0] * u + m[1] * v + m[2]), (int)floor(m[3] * u + m[4] * v + m[5]));
         if (T >= 0.999f)
            continue; // no plastic in front of this texel
         o[3] = (uint8_t)std::clamp((int)lroundf((float)o[3] * T), 0, 255);
         if (addBlend)
         {
            o[0] = (uint8_t)std::clamp((int)lroundf((float)o[0] * T), 0, 255);
            o[1] = (uint8_t)std::clamp((int)lroundf((float)o[1] * T), 0, 255);
            o[2] = (uint8_t)std::clamp((int)lroundf((float)o[2] * T), 0, 255);
         }
         velati++;
      }
   if (velati == 0)
   {
      s_veloNo.insert(key); // no plastic over a single texel of it: keep drawing the original (no memory spent)
      return false;
   }
   VeloImg vi;
   vi.w = w;
   vi.h = h;
   vi.tex = BaseTexture::Create(w, h, BaseTexture::SRGBA);
   if (!vi.tex)
   {
      s_veloNo.insert(key);
      return false;
   }
   BaseTexture::Update(vi.tex, w, h, BaseTexture::SRGBA, out.data());
   rd->m_texMan.SetDirty(vi.tex.get());
   vi.sampler = rd->m_texMan.LoadTexture(vi.tex.get(), true /* keep the baked 8 bits values as they are */);
   if (!vi.sampler)
   {
      PLOGW << "Play2D: veiled copy of image " << img->GetName() << " not loadable, flasher " << fl->GetName() << " drawn unveiled";
      vi.tex.reset();
      s_veloNo.insert(key);
      return false;
   }
   out.clear();
   out.shrink_to_fit(); // the pixels of the copy are on the device now
   s_veloImgsBytes += bytes;
   s_veloImgs.emplace(key, std::move(vi));
   PLOGI << "Play2D: veiled copy of image " << img->GetName() << " for flasher " << fl->GetName() << " (" << quando << "): " << w << 'x' << h << ", "
         << velati << " of " << (long long)w * h << " texels veiled, " << (double)bytes / 1048576.0 << " MB";
   return true;
}

// R16Z_2d (2026-12-06): reads velo.bin and builds the veiled copies of the images of the live flashers that have a see-through plastic over
// at least one texel of their rectangle. A folder without velo.bin, or without the camera of the bake, keeps drawing every flasher as
// before.
static void LoadVeloFlashers(const std::filesystem::path& folder, const nlohmann::json& tj, int W, int H)
{
   // R16Z_4 (07/12/2026): the bake already made the veiled copies (play2d.json "velati"): they are only loaded here, with the loader of
   // the table images, and NOTHING is computed (no velo.bin needed, no pixel work at load).
   RenderDevice* const rdBake = g_pplayer && g_pplayer->m_renderer ? g_pplayer->m_renderer->m_renderDevice : nullptr;
   if (!s_veloBake.empty() && rdBake)
   {
      const auto tLoad = std::chrono::steady_clock::now();
      int fatti = 0;
      for (Flasher* const fl : s_flashers)
      {
         const FlasherData& d = fl->m_d;
         if (!d.m_isVisible || d.m_renderMode != FlasherData::RenderMode::FLASHER || d.m_color == 0)
            continue;
         if (s_flaCotti.count(fl->GetName()) || s_scriptCotti.count(fl->GetName()))
            continue;
         Texture* const img = g_pplayer->m_ptable->GetImage(d.m_szImageA);
         if (!img || s_veloBake.find(img->GetName()) == s_veloBake.end())
            continue;
         fatti += VeloFlasherImage(rdBake, fl, img, d.m_addBlend != FlasherData::AB_NONE, "from the bake") ? 1 : 0;
      }
      PLOGI << "Play2D: " << fatti << " veiled copies loaded from the bake (" << s_veloBake.size() << " in play2d.json), nothing computed, "
            << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tLoad).count() << " ms at load";
      return;
   }
   if (!tj.contains("velo"))
   {
      PLOGI << "Play2D: play2d.json cites no velo.bin and no velati, the live flashers are not veiled";
      return;
   }
   if (!s_haveVP || W <= 0 || H <= 0)
   {
      PLOGW << "Play2D: no camera of the bake, the live flashers are not veiled";
      return;
   }
   const std::filesystem::path fv = folder / tj.value("velo", "velo.bin"s);
   std::error_code ec;
   const auto bytes = std::filesystem::file_size(fv, ec);
   if (ec || bytes != (uintmax_t)((size_t)W * (size_t)H))
   {
      PLOGW << "Play2D: velo.bin not usable (" << (ec ? 0 : (long long)bytes) << " bytes, " << (size_t)W * (size_t)H
            << " pixels), the live flashers are not veiled";
      return;
   }
   const auto tVelo = std::chrono::steady_clock::now();
   s_velo.assign((size_t)W * (size_t)H, 255);
   s_veloW = W;
   s_veloH = H;
   {
      std::ifstream vf(fv, std::ios::binary);
      vf.read(reinterpret_cast<char*>(s_velo.data()), (std::streamsize)s_velo.size());
      if (!vf)
      {
         PLOGW << "Play2D: velo.bin not readable, the live flashers are not veiled";
         s_velo.clear();
         s_veloW = s_veloH = 0;
         return;
      }
   }
   // Candidates: the flashers this file draws LIVE (the baked ones and those drawn by a part of the script have the plastic inside their
   // baked image already)
   struct Candidato
   {
      Flasher* fl;
      Texture* img;
      int plastica; // baked pixels of its rectangle with a plastic in front: the order of the copies
   };
   vector<Candidato> cand;
   for (Flasher* const fl : s_flashers)
   {
      const FlasherData& d = fl->m_d;
      if (!d.m_isVisible || d.m_renderMode != FlasherData::RenderMode::FLASHER || d.m_color == 0)
         continue;
      if (s_flaCotti.count(fl->GetName()) || s_scriptCotti.count(fl->GetName()))
         continue;
      Texture* const img = g_pplayer->m_ptable->GetImage(d.m_szImageA);
      if (!img)
         continue;
      float px[4], py[4], tu[4], tv[4];
      if (!FlasherCornersBaked(fl, px, py, tu, tv))
         continue;
      const int x0 = std::max(0, (int)floorf(std::min({ px[0], px[1], px[2], px[3] }))), x1 = std::min(W, (int)ceilf(std::max({ px[0], px[1], px[2], px[3] })));
      const int y0 = std::max(0, (int)floorf(std::min({ py[0], py[1], py[2], py[3] }))), y1 = std::min(H, (int)ceilf(std::max({ py[0], py[1], py[2], py[3] })));
      int plastica = 0;
      for (int y = y0; y < y1; y++)
         for (int x = x0; x < x1; x++)
            if (VeloT(x, y) < 0.999f)
               plastica++;
      if (plastica > 0)
         cand.push_back({ fl, img, plastica });
   }
   std::sort(cand.begin(), cand.end(), [](const Candidato& a, const Candidato& b) { return a.plastica > b.plastica; });
   RenderDevice* const rd = g_pplayer && g_pplayer->m_renderer ? g_pplayer->m_renderer->m_renderDevice : nullptr;
   if (!rd)
   {
      PLOGW << "Play2D: no render device, the live flashers are not veiled";
      s_velo.clear();
      s_veloW = s_veloH = 0;
      return;
   }
   int fatti = 0;
   for (const Candidato& c : cand)
      fatti += VeloFlasherImage(rd, c.fl, c.img, c.fl->m_d.m_addBlend != FlasherData::AB_NONE, "load") ? 1 : 0;
   PLOGI << "Play2D: " << fatti << " flashers veiled by the see-through plastics (" << cand.size() << " candidates of " << s_flashers.size() << "), "
         << (double)s_veloImgsBytes / 1048576.0 << " MB of veiled copies, velo.bin " << (double)s_velo.size() / 1048576.0 << " MB, "
         << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tVelo).count() << " ms at load";
}

bool RispostaCabinato(PinTable* table)
{
   if (Export2D::IsEnabled())
      return true; // the 2D bake is running
   return table != nullptr && table->GetSettings().GetPlayer_Play2DMode() == 2 && IsReady(table); // the 2D game is playing a package
}

bool IsReady(PinTable* table)
{
   if (table != s_table)
   {
      Release();
      s_table = table;
   }
   if (s_state < 0)
   {
      s_state = 0;
      const std::filesystem::path tablePath = table->m_filename;
      const std::filesystem::path folder = tablePath.parent_path() / (tablePath.stem().string() + "_2d");
      if (std::filesystem::exists(folder / "fondo.png"))
      {
         LoadLayer(s_fondo, folder / "fondo.png");
         LoadLayer(s_sopra, folder / "sopra.png");
         LoadLayer(s_palla, folder / "palla.png");
         for (int k = 0; k < 64; k++)
         {
            const std::filesystem::path pg = folder / (k ? "atlas_" + std::to_string(k) + ".png" : "atlas.png"s);
            if (!std::filesystem::exists(pg))
               break;
            s_atlas.emplace_back();
            LoadLayer(s_atlas.back(), pg);
         }
         try
         {
            std::ifstream f(folder / "play2d.json");
            const nlohmann::json j = nlohmann::json::parse(f);
            // format of the package (Play2DFormat.h): packages without the field are format 1
            const int formato = j.value("formato_play2d", 1);
            if (formato > Play2DFormat::PLAY2D_FORMAT)
            {
               s_avvisoFormato = "This 2D table was baked with a newer format (" + std::to_string(formato) + ") than this app can read ("
                  + std::to_string(Play2DFormat::PLAY2D_FORMAT) + "): it may look or play wrong. Update the app.";
               PLOGE << "Play2D: " << s_avvisoFormato;
            }
            else
               PLOGI << "Play2D: package format " << formato << " (this player reads up to " << Play2DFormat::PLAY2D_FORMAT << ")";
            s_soglia = j.value("soglia_sopra", s_soglia);
            if (j.contains("camera") && j.contains("inv_vp") && j["inv_vp"].size() == 16 && std::filesystem::exists(folder / "distanza.bin"))
            {
               for (int k = 0; k < 3; k++)
                  s_cam[k] = j["camera"][k].get<double>();
               for (int k = 0; k < 16; k++)
                  s_invVP[k] = j["inv_vp"][k].get<double>();
               s_zNear = j.value("z_vicino", -1.0);
               double inv[16];
               for (int k = 0; k < 16; k++)
                  inv[k] = j["inv_vp"][k].get<double>();
               s_haveVP = Invert4(inv, s_vp);
               const int w = j.value("larghezza", 0), h = j.value("altezza", 0);
               s_dist.resize((size_t)w * h);
               std::ifstream df(folder / "distanza.bin", std::ios::binary);
               df.read(reinterpret_cast<char*>(s_dist.data()), s_dist.size() * sizeof(float));
               // R16X (2026-12-06): fondo.png is not read in main memory any more (the ball is not covered by a patch of the
               // static table, so its colors are not needed); the map has to have exactly one distance per baked pixel
               std::error_code ec;
               const auto distBytes = std::filesystem::file_size(folder / "distanza.bin", ec);
               if (!df || ec || distBytes != (uintmax_t)(s_dist.size() * sizeof(float)))
               {
                  PLOGE << "Play2D: distanza.bin not usable (" << (ec ? 0 : (long long)distBytes) << " bytes, " << s_dist.size() << " pixels), ball cover off";
                  s_dist.clear();
               }
               else
               {
                  PLOGI << "Play2D: exact ball cover on (per pixel)";
                  if (j.contains("trasparenza") && j["trasparenza"].is_object())
                  {
                     const auto& tj = j["trasparenza"];
                     const std::filesystem::path ft = folder / tj.value("file", "trasparenza.bin"s), fo = folder / tj.value("distanza_opaca", "distanza_opaca.bin"s);
                     s_distOpaque.resize((size_t)w * h);
                     s_trasp.resize((size_t)w * h);
                     std::ifstream of(fo, std::ios::binary), tf(ft, std::ios::binary);
                     of.read(reinterpret_cast<char*>(s_distOpaque.data()), s_distOpaque.size() * sizeof(float));
                     tf.read(reinterpret_cast<char*>(s_trasp.data()), s_trasp.size());
                     if (!of || !tf || tj.value("byte_pixel", 1) != 1)
                     {
                        PLOGE << "Play2D: transparency map not usable, balls under see-through parts stay hidden";
                        s_distOpaque.clear();
                        s_trasp.clear();
                     }
                     else
                     {
                        PLOGI << "Play2D: transparency map on (balls seen through see-through parts)";
                        // R17H (07/12/2026): colour of the plastic V = C0 - t·T (positive and negative part), baked only on
                        // the pixels of the see-through parts. It replaces the R17B veil C0 - T, which left (1 - t)·C0 in the
                        // ball: the table behind it stayed visible through the ball (director's report R17H).
                        const string pp = tj.value("plastica_piu", ""s), pm = tj.value("plastica_meno", ""s);
                        if (!pp.empty() && !pm.empty())
                        {
                           LoadCpuImage(folder / pp, s_plasticaPiu);
                           LoadCpuImage(folder / pm, s_plasticaMeno);
                           PLOGI << "Play2D: R17H plastic colour V (ball under see-through parts) " << pp << " / " << pm;
                        }
                     }
                  }
               }
            }
            // R16Z_4 (07/12/2026): the veiled copies of the flasher images written by the bake (velati/<image>.png), loaded at the end with
            // the same loader of the table images. A missing file falls back to computing the copy here (the road of R16Z_2h).
            if (j.contains("velati") && j["velati"].is_array())
               for (const auto& jv : j["velati"])
               {
                  const string nomeImg = jv.value("immagine", ""s), file = jv.value("file", ""s);
                  if (nomeImg.empty() || file.empty())
                     continue;
                  const std::filesystem::path p = folder / file;
                  std::error_code vec;
                  if (std::filesystem::exists(p, vec))
                     s_veloBake[nomeImg] = p;
                  else
                     PLOGW << "Play2D: veiled copy " << PathToUTF8(p) << " of image " << nomeImg << " missing, it is computed at load";
               }
            s_bakedW = j.value("larghezza", 1.f);
            s_bakedH = j.value("altezza", 1.f);
            s_haveBackglassRect = s_haveScoreRect = false;
            if (j.contains("schermo"))
            {
               const nlohmann::json& sc = j["schermo"];
               auto rect = [&](const char* key, float* r) -> bool
               {
                  if (!sc.contains(key) || !sc[key].is_array() || sc[key].size() != 4)
                     return false;
                  for (int k = 0; k < 4; k++)
                     r[k] = sc[key][k].get<float>();
                  return true;
               };
               s_haveBackglassRect = rect("backglass", s_backglassRect);
               s_haveScoreRect = rect("punteggio", s_scoreRect);
               // R21M (08/12/2026): the package carries the band of the live score display, measured by the bake. On the phone
               // the ScoreView output is DISABLED by default (the score display is hidden unless the user turns it on), so it
               // is turned on here, embedded in the playfield, where the bake measured it. Live only: nothing is written in the
               // settings, and a package without the band leaves everything as it is.
               if (s_haveScoreRect && g_pplayer->m_scoreViewOutput.GetMode() == VPX::RenderOutput::OM_DISABLED)
               {
                  g_pplayer->m_scoreViewOutput.SetMode(g_pplayer->m_ptable->GetSettings(), VPX::RenderOutput::OM_EMBEDDED);
                  PLOGI << "Play2D: score display in the top band on (embedded), rect " << s_scoreRect[0] << ' ' << s_scoreRect[1] << ' ' << s_scoreRect[2] << ' '
                        << s_scoreRect[3];
               }
            }
            s_profFolder = PathToUTF8(folder); // R21A: where the depth maps of the poses are read from
            if (j.contains("parti"))
               for (const auto& jp : j["parti"])
               {
                  const string name = jp.value("nome", ""s);
                  IEditable* found = (name == "palla" && !table->GetParts().empty()) ? table->GetParts()[0] : nullptr;
                  for (IEditable* part : table->GetParts())
                     if (part->GetName() == name)
                        found = part;
                  if (!found)
                     continue;
                  SpritePart sp { found, jp.value("tipo", ""s), {} };
                  for (const auto& jf : jp["fotogrammi"])
                  {
                     Frame fr { jf.value("valore", 0.f), jf.value("x", 0.f), jf.value("y", 0.f), jf.value("w", 0.f), jf.value("h", 0.f), jf.value("u0", 0.f),
                        jf.value("v0", 0.f), jf.value("u1", 0.f), jf.value("v1", 0.f), jf.value("bx", 0.f), jf.value("by", 0.f) };
                     // R18D: ring offset and skirt tilt of a bumper pose (absent in an older package: the old behaviour)
                     fr.anello = jf.value("anello", fr.value);
                     fr.rotx = jf.value("gonna_rotx", 0.f);
                     fr.roty = jf.value("gonna_roty", 0.f);
                     fr.page = jf.value("pagina", 0);
                     fr.posa = jf.value("posa", 0); // R18H: index of the registry pose
                     // R21A (08/12/2026): depth and opacity of this pose (absent in the packages of before: unchanged)
                     if (jf.contains("prof") && jf["prof"].is_object())
                     {
                        const nlohmann::json& pr = jf["prof"];
                        fr.profFile = pr.value("file", ""s);
                        fr.haProf = !fr.profFile.empty() && pr.value("w", 0) > 0 && pr.value("h", 0) > 0;
                        fr.profBase = pr.value("base", 0.f);
                        fr.profScala = pr.value("scala", 0.25f);
                        fr.opacita = pr.value("opacita", 1.f);
                     }
                     // R20D: the colour pair and the intensity really cooked for this light image (absent: old package)
                     fr.immagine = jf.value("immagine", ""s); // R20D: appearance of the ball of this image
                     fr.decal = jf.value("decal", ""s);
                     fr.decalMode = jf.value("decal_mode", -1);
                     if (jf.contains("bagliore") && jf["bagliore"].is_object()) // R20D: the glow sprite of this colour
                     {
                        const nlohmann::json& bg = jf["bagliore"];
                        fr.haBagliore = true;
                        fr.bagPagina = bg.value("pagina", -1);
                        fr.bagU0 = bg.value("u0", 0.f);
                        fr.bagV0 = bg.value("v0", 0.f);
                        fr.bagU1 = bg.value("u1", 1.f);
                        fr.bagV1 = bg.value("v1", 1.f);
                        fr.bagW = bg.value("w", 0.f);
                        fr.bagH = bg.value("h", 0.f);
                        fr.bagPremoltiplicato = bg.value("premoltiplicato", 0) != 0; // R21B
                     }
                     fr.colore = jf.value("colore", -1);
                     fr.colorePieno = jf.value("colore_pieno", -1);
                     fr.intensitaCotta = jf.value("intensita_cotta", -1.f);
                     fr.k = jf.value("k", 0.f); // R20D2: coefficient of the halo of a light that tinges
                     // R20D4: one coefficient per channel; a package with the single k of R20D2 keeps working (same value)
                     if (jf.contains("k_rgb") && jf["k_rgb"].is_array() && jf["k_rgb"].size() == 3)
                     {
                        fr.kr = jf["k_rgb"][0].get<float>();
                        fr.kg = jf["k_rgb"][1].get<float>();
                        fr.kb = jf["k_rgb"][2].get<float>();
                     }
                     else
                        fr.kr = fr.kg = fr.kb = fr.k;
                     fr.errore = jf.value("errore", 0.f);
                     const string mode = jf.value("modo", ""s);
                     fr.mode = mode == "ruota" ? 1 : mode == "stringi" ? 2 : 0;
                     if (fr.mode && jf.contains("perno") && jf["perno"].size() == 2)
                     {
                        fr.px = jf["perno"][0].get<float>();
                        fr.py = jf["perno"][1].get<float>();
                        fr.sense = jf.value("verso", 1.f);
                        if (jf.contains("asse") && jf["asse"].size() == 2)
                        {
                           fr.ax = jf["asse"][0].get<float>();
                           fr.ay = jf["asse"][1].get<float>();
                        }
                        fr.smin = jf.value("scala_min", 0.02f);
                     }
                     else
                        fr.mode = 0;
                     sp.frames.push_back(fr);
                  }
                  sp.spinProp = jp.value("proprieta_giro", ""s);
                  sp.imageProp = jp.value("proprieta_immagine", ""s);
                  if (jp.contains("immagini") && jp["immagini"].is_array())
                     for (const auto& im : jp["immagini"])
                        sp.images.push_back(im.get<string>());
                  sp.showHide = jp.value("mostra_nascondi", true);
                  sp.withFlipper = jp.value("con_paletta", false);
                  // R20D: a moving light (image baked where the light stands in the .vpx, translated here every frame)
                  sp.mobile = jp.value("mobile", false);
                  if (jp.contains("rif") && jp["rif"].is_array() && jp["rif"].size() == 3)
                  {
                     sp.rifX = jp["rif"][0].get<float>();
                     sp.rifY = jp["rif"][1].get<float>();
                     sp.rifZ = jp["rif"][2].get<float>();
                  }
                  // R20D2: a light that tinges (its halo multiplies the table): the game rebuilds it, see DrawLightsPass
                  sp.tinge = jp.value("tinge", false);
                  sp.falloff = jp.value("falloff", 0.f);
                  sp.falloffPower = jp.value("falloff_power", 1.f);
                  sp.modula = jp.value("modula", 1.f);
                  // R18H: the numeric fields of a «registro» part (name of the property, way, values of every pose, step)
                  if (jp.contains("campi") && jp["campi"].is_array())
                     for (const auto& jc : jp["campi"])
                     {
                        SpritePart::CampoRegistro c;
                        c.nome = jc.value("nome", ""s);
                        c.angolo = jc.value("modo", ""s) == "angolo";
                        c.passo = jc.value("passo", 1.f);
                        if (jc.contains("valori") && jc["valori"].is_array())
                           for (const auto& v : jc["valori"])
                              c.valori.push_back(v.get<float>());
                        if (!c.nome.empty())
                           sp.campi.push_back(std::move(c));
                     }
                  if (!sp.frames.empty())
                     s_parts.push_back(std::move(sp));
               }
            // R20D (07/12/2026): what the package says about the lights, said once in the log so that a bake can be checked
            // without looking at the pictures: how many light parts carry colours and how many lights move.
            {
               int conColori = 0, mobili = 0, fotogrammiColore = 0;
               for (const SpritePart& sp : s_parts)
               {
                  if (sp.kind != "luce" && sp.kind != "luce_alone")
                     continue;
                  bool colori = false;
                  for (const Frame& f : sp.frames)
                     colori |= f.colore >= 0;
                  if (colori)
                  {
                     conColori++;
                     fotogrammiColore += (int)sp.frames.size();
                  }
                  mobili += sp.mobile;
               }
               PLOGI << "Play2D: R20D lights: " << conColori << " parts with colours (" << fotogrammiColore << " frames), " << mobili << " moving";
            }
            // R16X (2026-12-06): the pixels of the ball images on the CPU, for the pages the frames of the 'palla' part use
            // only, plus palla.png (the plain ball of the old folders and of the PLAY2D_PALLA_SEMPLICE test). Without them a
            // ball cannot be masked, so there is no ball cover at all (R16X is the ball cover, see DrawBallMasked).
            {
               std::set<int> pagine;
               for (const SpritePart& sp : s_parts)
                  if (sp.kind == "palla")
                     for (const Frame& f : sp.frames)
                        pagine.insert(f.page);
               for (const int pg : pagine)
               {
                  const std::filesystem::path fp = folder / (pg ? "atlas_" + std::to_string(pg) + ".png" : "atlas.png"s);
                  if (!LoadCpuImage(fp, s_ballPages[pg]))
                     s_ballPages.erase(pg); // DrawBallMasked then draws the ball whole
                  else
                     PLOGI << "Play2D: ball pixels in main memory from page " << pg << " (" << s_ballPages[pg].w << 'x' << s_ballPages[pg].h << ')';
               }
               LoadCpuImage(folder / "palla.png", s_ballSimple); // a table without the 'palla' part draws this one
            }
            for (IEditable* part : table->GetParts())
               if (part->GetItemType() == eItemFlasher)
                  s_flashers.push_back(static_cast<Flasher*>(part));
            // Baked flashers (R16J): which of them have a nucleus / halo image; the others stay drawn live as before
            for (size_t k = 0; k < s_parts.size(); k++)
            {
               const string& kind = s_parts[k].kind;
               if (kind != "flasher" && kind != "flasher_alone")
                  continue;
               const auto it = s_flaCotti.emplace(s_parts[k].part->GetName(), std::make_pair(-1, -1)).first;
               if (kind == "flasher")
                  it->second.first = (int)k;
               else
                  it->second.second = (int)k;
            }
            int cotti = 0;
            for (Flasher* fl : s_flashers)
               cotti += s_flaCotti.count(fl->GetName()) ? 1 : 0;
            PLOGI << "Play2D: " << cotti << " of " << s_flashers.size() << " flashers baked (" << s_flashers.size() - cotti
                  << " live: dynamic / DMD / not visible in the bake)";
            // R16T, 2026-12-06: which flashers are drawn by a baked part of the script instead (they are skipped in DrawFlashers)
            for (const SpritePart& sp : s_parts)
               if (sp.kind == "script" || sp.kind == "script_rot" || sp.kind == "script_img" || sp.kind == "registro")
                  s_scriptCotti.insert(sp.part->GetName());
            int scriptFla = 0;
            for (Flasher* fl : s_flashers)
               scriptFla += s_scriptCotti.count(fl->GetName()) ? 1 : 0;
            PLOGI << "Play2D: " << scriptFla << " of " << s_flashers.size() << " flashers drawn by a baked part of the script ("
                  << s_flashers.size() - scriptFla << " not)";
            PLOGI << "Play2D: " << s_parts.size() << " baked moving parts, " << s_flashers.size() << " flashers in the table";
            // R16Z_2d (2026-12-06): the veiled copies of the images of the flashers that are drawn live AND have a see-through plastic
            // in front of them. It has to stay here: after s_flashers, s_flaCotti and s_scriptCotti are known (the flashers drawn from
            // a baked image or by a part of the script must not be veiled twice) and after the size and the camera of the bake are read.
            if (j.contains("trasparenza") && j["trasparenza"].is_object())
               LoadVeloFlashers(folder, j["trasparenza"], (int)s_bakedW, (int)s_bakedH);
            // R16X_2b (2026-12-06): what VPX will animate on a bumper hit, read from the values Bumper::UpdateAnimation uses:
            // limit = ringDropOffset + heightScale / 2 (how far the ring goes down), ringSpeed (per millisecond) and the hit
            // event flag. Without the hit event, or with no speed or no depth, VPX does not animate that bumper: it is written
            // here and Play2D animates nothing for it instead of inventing an effect VPX does not have.
            {
               int nBump = 0, nAnim = 0, nCotti = 0;
               for (IEditable* part : table->GetParts())
               {
                  if (part->GetItemType() != eItemBumper)
                     continue;
                  const Bumper* const b = static_cast<const Bumper*>(part);
                  const float limit = b->m_d.m_ringDropOffset + b->m_d.m_heightScale * 0.5f;
                  bool baked = false;
                  for (const SpritePart& sp : s_parts)
                     if (sp.part == part && sp.kind == "bumper" && !sp.frames.empty())
                        baked = true;
                  nBump++;
                  nCotti += baked ? 1 : 0;
                  const bool anim = baked && limit > 0.f && b->m_d.m_ringSpeed > 0.f && b->m_d.m_hitEvent;
                  nAnim += anim ? 1 : 0;
                  PLOGI << "Play2D bumper " << b->GetName() << ": ringSpeed " << b->m_d.m_ringSpeed << ", limit " << limit
                        << ", hitEvent " << (b->m_d.m_hitEvent ? "true" : "false") << ", baked " << (baked ? "yes" : "no") << ", "
                        << (anim ? "animated by VPX" : "bumper senza animazione in VPX") << " (2*limit/ringSpeed = "
                        << (b->m_d.m_ringSpeed > 0.f ? 2.f * limit / b->m_d.m_ringSpeed : 0.f) << " ms)";
               }
               PLOGI << "Play2D: " << nAnim << " of " << nBump << " bumpers animated on a hit (" << nCotti
                     << " baked, the others not drawn by Play2D)";
            }
         }
         catch (const std::exception& e)
         {
            PLOGE << "Play2D: play2d.json not readable: " << e.what();
         }
         s_state = s_fondo.sampler ? 1 : 0;
      }
      PLOGI << "Play2D: baked folder " << PathToUTF8(folder) << (s_state ? " ready" : " not found, normal 3D rendering");
   }
   // R21B (08/12/2026): PROOF REGISTER switch ([Player] Play2DDiagnostica), read ONCE here at load: when it is off the
   // whole register costs a single test on a boolean per frame (see Play2DDiag), and nothing is written to the log.
   s_diag = s_state == 1 && table != nullptr && table->GetSettings().GetPlayer_Play2DDiagnostica();
   // R21C (08/12/2026): the counter of the frames the display really shows is collected only when somebody reads it: the
   // number on the screen ([Player] ShowFPS) or the proof register. With both off nothing is collected (one test per frame).
   FramesShown::SetEnabled(s_state == 1 && table != nullptr
      && (table->GetSettings().GetPlayer_ShowFPS() != 0 || table->GetSettings().GetPlayer_Play2DDiagnostica()));
   static bool s_diagDetto = false; // R21B: the line below says it ONCE (IsReady is called again and again while loading)
   if (s_diag && !s_diagDetto)
   {
      s_diagDetto = true;
      PLOGI << "Play2D DIAG: registro acceso ([Player] Play2DDiagnostica = 1), una riga al secondo e una subito ad ogni cambio di stato o colore di una luce che tinge";
   }
   return s_state == 1;
}


void Release()
{
   MisuraRiassunto(); // measurement tool (PLAY2D_MISURA): summary of the play, nothing when it is off
   for (Cover& c : s_covers)
      for (auto& t : c.tex)
         if (t && g_pplayer && g_pplayer->m_renderer)
            g_pplayer->m_renderer->m_renderDevice->m_texMan.UnloadTexture(t.get());
   s_covers.clear();
   s_dist.clear();
   s_distOpaque.clear();
   s_trasp.clear();
   s_plasticaPiu = BallImage();
   s_plasticaMeno = BallImage();
   s_ballPages.clear(); // R16X: the ball pixels in main memory
   // R16Z_2d (2026-12-06): the veiled copies of the images of the live flashers, and velo.bin (kept to veil an image the script gives
   // a flasher later), freed like the other textures of this file
   for (auto& [key, vi] : s_veloImgs)
   {
      if (g_pplayer && g_pplayer->m_renderer)
      {
         if (vi.tex)
            g_pplayer->m_renderer->m_renderDevice->m_texMan.UnloadTexture(vi.tex.get());
         if (vi.bakeTex)
            g_pplayer->m_renderer->m_renderDevice->m_texMan.UnloadTexture(vi.bakeTex);
      }
      delete vi.bakeTex; // R16Z_4: the copy loaded from the bake is a Texture of our own, like the baked layers
      vi.bakeTex = nullptr;
   }
   s_veloImgs.clear();
   s_veloNo.clear();
   s_veloBake.clear();
   s_veloImgsBytes = 0;
   s_velo.clear();
   s_veloW = s_veloH = 0;
   s_ballSimple = BallImage();
   s_parts.clear();
   s_flashers.clear();
   s_flaCotti.clear();
   s_scriptCotti.clear();
   vector<Layer*> layers { &s_fondo, &s_sopra, &s_palla };
   for (Layer& l : s_atlas)
      layers.push_back(&l);
   for (Layer* l : layers)
   {
      if (l->tex && g_pplayer && g_pplayer->m_renderer)
         g_pplayer->m_renderer->m_renderDevice->m_texMan.UnloadTexture(l->tex);
      delete l->tex;
      l->tex = nullptr;
      l->sampler = nullptr;
   }
   s_atlas.clear();
   s_state = -1;
   s_table = nullptr;
}

// Textured quad in clip space ([-1,1], y up), with alpha blending
// R21E (08/12/2026, director): «copiaPiena» draws the quad WITHOUT blending (the colour of the image replaces the target,
// its alpha is written as it is). Only the background uses it: in VPX a light does not light the backdrop, so the shape of
// the table must stay in the alpha of the target (bagliori drawn with SRCBLEND = DST_ALPHA, R21B) while the colour of the
// backdrop — which is in fondo.png and has nothing behind it in the distance map — must be SEEN and not multiplied by the
// alpha of the table (a table whose backdrop is not black, e.g. Pokémon, came out black below the playfield).
static void DrawQuad(RenderDevice* rd, const Layer& l, float x0, float y0, float x1, float y1, float u0 = 0.f, float v0 = 0.f, float u1 = 1.f, float v1 = 1.f,
   const int misura = MT_PEZZI, const bool copiaPiena = false)
{
   if (!l.sampler)
      return;
   // (x0,y0) bottom left, (x1,y1) top right in clip space; v0 is the top row of the image
   Vertex3D_NoTex2 v[4] = {
      { x1, y1, 0.f, 0.f, 0.f, 1.f, u1, v0 },
      { x0, y1, 0.f, 0.f, 0.f, 1.f, u0, v0 },
      { x1, y0, 0.f, 0.f, 0.f, 1.f, u1, v1 },
      { x0, y0, 0.f, 0.f, 0.f, 1.f, u0, v1 } };
   FitVerts(v, 4);
   MisuraQuad(misura, v);
   Shader* const sh = rd->m_DMDShader;
   const vec4 white(1.f, 1.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::vColor_Intensity, &white);
   sh->SetTechnique(ShaderTechnique::basic_noDMD);
   sh->SetTexture(ShaderUniform::tex_sprite, l.sampler, SamplerFilter::SF_BILINEAR, SamplerAddressMode::SA_CLAMP, SamplerAddressMode::SA_CLAMP);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   if (copiaPiena)
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_FALSE); // R21E: the colour of the image, not src*srcA
   rd->DrawTexturedQuad(sh, v, true, NextDepth());
   if (copiaPiena)
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_TRUE); // the layers after the background blend as before
}

// R16X (2026-12-06): the ball image to draw for a ball position: the baked VPX ball (metal and reflections) closest to it,
// or nullptr for the plain palla.png (no 'palla' part in this bake, or the PLAY2D_PALLA_SEMPLICE test). Both DrawBall and
// DrawBallMasked ask here, so they always draw the same frame.
static const Frame* BallBestFrame(const Ball* const ball)
{
   static const bool plain = std::getenv("PLAY2D_PALLA_SEMPLICE") != nullptr;
   if (plain || !ball)
      return nullptr;
   const vec3& p = ball->GetPosition();
   // R20D (07/12/2026): the bake makes a ball for EVERY appearance the game registry saw («tavolo|Palla»): the frame drawn is
   // the one of the appearance the ball has NOW (VPX gives image, decal mode and decal image to a ball when it is created) and,
   // among those, the nearest position. A package of before has no appearance: the frame stays the nearest one, as before.
   const string img = ball->m_d.m_szImage, dec = ball->m_d.m_imageDecal;
   const int dm = ball->m_d.m_decalMode ? 1 : 0;
   const Frame* vicino = nullptr;
   const Frame* uguale = nullptr;
   const Frame* oggi = nullptr;
   double dVicino = 1e30, dUguale = 1e30;
   bool conAspetto = false;
   for (const SpritePart& sp : s_parts)
      if (sp.kind == "palla")
         for (const Frame& f : sp.frames)
         {
            const double d = (double)sqrf(f.bx - p.x) + (double)sqrf(f.by - p.y);
            if (!vicino || d < dVicino)
            {
               vicino = &f;
               dVicino = d;
            }
            if (!oggi)
               oggi = &f;
            if (f.decalMode < 0)
               continue;
            conAspetto = true;
            if (f.immagine != img || f.decalMode != dm || f.decal != dec)
               continue;
            if (!uguale || d < dUguale)
            {
               uguale = &f;
               dUguale = d;
            }
         }
   if (!conAspetto)
      return vicino; // an older package: the nearest position, exactly as before
   if (uguale)
      return uguale;
   static std::set<string> detto;
   const string chiave = img + "|" + std::to_string(dm) + "|" + dec;
   if (detto.insert(chiave).second)
      PLOGI << "Play2D: no baked ball for the appearance \"" << img << "\" decal mode " << dm << " decal \"" << dec
            << "\", the appearance of the bake is drawn";
   return oggi ? oggi : vicino;
}

static void DrawBall(RenderDevice* rd, const ModelViewProj& mvp, Ball* ball)
{
   const vec3& p = ball->GetPosition();
   const float r = ball->GetRadius();
   Vertex3Ds c;
   float rx;
   ProjectBall(mvp, p, r, c.x, c.y, rx);
   const RenderTarget* const out = g_pplayer->m_renderer->GetPrimaryView()->GetOutput();
   const float ry = s_haveVP ? rx * s_bakedW / s_bakedH : rx * (float)out->GetWidth() / (float)out->GetHeight();
   // Baked VPX ball (metal and reflections) closest to the current position, stretched to the current projected size
   if (const Frame* const best = BallBestFrame(ball))
      DrawQuad(rd, Page(*best), c.x - rx, c.y - ry, c.x + rx, c.y + ry, best->u0, best->v0, best->u1, best->v1, MT_PALLE);
   else
      DrawQuad(rd, s_palla, c.x - rx, c.y - ry, c.x + rx, c.y + ry, 0.f, 0.f, 1.f, 1.f, MT_PALLE);
}

// Height (VPX units) of the static table seen in a baked pixel, -1e9 where it is empty (defined after the cover: used by its
// diagnostic PLAY2D_COPERTURA)
static float TableHeightAt(int X, int Y);

// Bilinear sample of an RGBA8 image at a pixel coordinate (clamped at the edges): the same filtering the GPU does on a sprite,
// so the ball pixels taken here are the ones the ball image the game draws has (R16X)
static void SampleBilinear(const BallImage& img, const double fx, const double fy, float out[4])
{
   const double xc = std::clamp(fx, 0.0, (double)(img.w - 1)), yc = std::clamp(fy, 0.0, (double)(img.h - 1));
   const int ix = (int)xc, iy = (int)yc;
   const int ix1 = std::min(ix + 1, img.w - 1), iy1 = std::min(iy + 1, img.h - 1);
   const float ax = (float)(xc - (double)ix), ay = (float)(yc - (double)iy);
   const uint8_t* const p00 = img.px + ((size_t)iy * img.w + ix) * 4;
   const uint8_t* const p10 = img.px + ((size_t)iy * img.w + ix1) * 4;
   const uint8_t* const p01 = img.px + ((size_t)iy1 * img.w + ix) * 4;
   const uint8_t* const p11 = img.px + ((size_t)iy1 * img.w + ix1) * 4;
   for (int k = 0; k < 4; k++)
   {
      const float a = (float)p00[k] + ((float)p10[k] - (float)p00[k]) * ax;
      const float b = (float)p01[k] + ((float)p11[k] - (float)p01[k]) * ax;
      out[k] = a + (b - a) * ay;
   }
}

// R16X (2026-12-06) the ball, drawn only where it is visible. Owner's phone: a halo of the hidden ball stayed under the
// rotating black/green disc, and a border showed around the ball under the see-through red plastic ramp. Cause: the ball was
// drawn WHOLE and a patch of fondo.png (the static table, lights off, every part at rest) was drawn over it. Inside the patch
// everything the game had drawn live disappeared (lights, flashers, parts of the script, parts at rest), and the patch was
// wider than the ball image (1.35 x the projected radius, then grown by 2 px): that ring of static table was the halo.
// Now the pixels of the ball image come from the CPU copy of its page, their alpha is multiplied by (1 - cover), where the
// cover of each baked pixel is computed here exactly as before (baked distance of the table against the depth of the REAL
// ball, see below) - no grown outline, the soft edge is already in the alpha of the ball image - and the result is drawn as
// ONE quad with alpha blending. Outside the ball nothing is touched, under the ball the live drawing stays, and the soft edge
// of the ball image is the only edge. General rule, no table name and no part name here (D-029).
static void DrawBallMasked(RenderDevice* rd, const ModelViewProj& mvp, Ball* ball, size_t idx)
{
   if (s_dist.empty())
      return;
   const int W = (int)s_bakedW, H = (int)s_bakedH;
   const vec3& p = ball->GetPosition();
   const float r = ball->GetRadius();
   Vertex3Ds c;
   float rx;
   ProjectBall(mvp, p, r, c.x, c.y, rx); // radius the ball has on screen (no margin: the ball is not covered any more)
   const RenderTarget* const out = g_pplayer->m_renderer->GetPrimaryView()->GetOutput();
   const float ry = s_haveVP ? rx * s_bakedW / s_bakedH : rx * (float)out->GetWidth() / (float)out->GetHeight();
   // The very frame DrawBall draws, and its pixels in main memory
   const Frame* const best = BallBestFrame(ball);
   const BallImage* img = nullptr;
   float u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
   if (best)
   {
      const auto it = s_ballPages.find(best->page);
      if (it != s_ballPages.end())
         img = &it->second;
      u0 = best->u0, v0 = best->v0, u1 = best->u1, v1 = best->v1;
   }
   else if (s_ballSimple.px)
      img = &s_ballSimple;
   if (!img || rx <= 0.f || ry <= 0.f)
   {
      // No ball pixels on the CPU (folder without them, file unreadable, out of memory): draw the ball whole, as before,
      // rather than not at all
      static bool said = false;
      if (!said)
      {
         said = true;
         PLOGW << "Play2D: ball pixels not in main memory, the ball is drawn whole (no cover)";
      }
      DrawBall(rd, mvp, ball);
      return;
   }
   // Rectangle of baked pixels under the projected ball disc, one pixel wider (the soft edge of the ball image)
   const int x0 = std::max(0, (int)floorf((c.x - rx + 1.f) * 0.5f * (float)W) - 1), x1 = std::min(W, (int)ceilf((c.x + rx + 1.f) * 0.5f * (float)W) + 1);
   const int y0 = std::max(0, (int)floorf((1.f - (c.y + ry)) * 0.5f * (float)H) - 1), y1 = std::min(H, (int)ceilf((1.f - (c.y - ry)) * 0.5f * (float)H) + 1);
   const int w = std::min(x1 - x0, PATCH), h = std::min(y1 - y0, PATCH);
   if (w <= 0 || h <= 0)
      return;
   const double rr = (double)r; // the real radius: the depth of the ball and the outline of what is covered
   // All the ray geometry in double (R16U): see the note on s_cam / s_invVP above
   const double oc[3] = { (double)p.x - s_cam[0], (double)p.y - s_cam[1], (double)p.z - s_cam[2] };
   const double oc2 = oc[0] * oc[0] + oc[1] * oc[1] + oc[2] * oc[2];
   const double* const m = s_invVP; // row vector convention: [x y z 1] * m
   static uint8_t hit[PATCH * PATCH]; // cover of each baked pixel of the rectangle, 0..255
   static uint8_t traspHit[PATCH * PATCH]; // R17B: 1 where the cover comes from a see-through part (not an opaque one)
   // Diagnostic, OFF by default (PLAY2D_COPERTURA=file, R16T 2026-12-06): why a ball is not covered. One block per ball
   // position (only when the ball has moved by more than half a unit): pixels of the ball disc, how many of them have the
   // table in front (s_dist < distance of the ball), what distanza.bin holds there and the height TableHeightAt reads, then
   // what came out of the cover patch. It changes nothing of what is drawn.
   static const bool dbg = std::getenv("PLAY2D_COPERTURA") != nullptr;
   static FILE* dbgOut = nullptr;
   static int dbgLines = 0;
   static std::map<size_t, Vertex3Ds> dbgLastPos;
   if (dbg && !dbgOut)
   {
      dbgOut = fopen(std::getenv("PLAY2D_COPERTURA"), "w");
      if (dbgOut)
         fprintf(dbgOut, "# Play2D cover diagnostic (PLAY2D_COPERTURA): one block per ball position\n"
                         "# disco = baked pixels whose ray hits the real ball, disco_margine = with the grown radius used for the cover\n"
                         "# R16X: the columns are the same, but the ball is not covered by a patch any more: the rectangle is the ball\n"
                         "# disc + 1 px (no 1.35 margin), 'coperti' counts the ball pixels the table hides and 'patch disegnata' is\n"
                         "# 'si' when the visible part of the ball was drawn\n");
   }
   int nDisc = 0, nDiscGrown = 0, nBehind = 0;
   const double rc = (double)r * 1.12; // only for the 'disco_margine' column: the grown radius of the old cover
   float dMin = 1e30f, dMax = -1e30f;
   double dSum = 0.0;
   const int cxPix = std::clamp((int)((c.x + 1.f) * 0.5f * (float)W), 0, std::max(0, W - 1));
   const int cyPix = std::clamp((int)((1.f - c.y) * 0.5f * (float)H), 0, std::max(0, H - 1));
   const size_t iCentro = (size_t)cyPix * W + cxPix;
   auto report = [&](const bool drawn, const int coperti)
   {
      if (!dbg || !dbgOut || dbgLines > 20000)
         return;
      const auto it = dbgLastPos.find(idx);
      if (it != dbgLastPos.end() && sqrf(it->second.x - p.x) + sqrf(it->second.y - p.y) + sqrf(it->second.z - p.z) < 0.25f)
         return;
      dbgLastPos[idx] = p;
      dbgLines++;
      fprintf(dbgOut,
         "palla %zu in %.1f %.1f %.1f (r %.2f): schermo cotto %.1f %.1f px raggio %.1f, riquadro %d %d %d %d, "
         "disco %d px (margine %d), con la tabella davanti (s_dist < distanza pallina) %d, s_dist %.1f..%.1f media %.1f, "
         "s_dist al centro %.1f, altezza letta al centro %.1f, coperti %d, patch disegnata %s\n",
         idx, p.x, p.y, p.z, r, c.x * 0.5f * (float)W + 0.5f * (float)W, (1.f - c.y) * 0.5f * (float)H, rx * 0.5f * (float)W, x0, y0, w, h, nDisc,
         nDiscGrown, nBehind, nDisc ? dMin : 0.f, nDisc ? dMax : 0.f, nDisc ? (float)(dSum / nDisc) : 0.f, s_dist.empty() ? -1.f : s_dist[iCentro],
         TableHeightAt(cxPix, cyPix), coperti, drawn ? "si" : "no (nessun pixel da coprire)");
      fflush(dbgOut);
   };
   // R17F (07/12/2026) PROOF REGISTER, OFF by default (PLAY2D_REGISTRO_PALLA=<file>): per ball position it counts the
   // pixels of the ball disc by branch (opaque table in front / see-through part with t applied / opaque-distance check
   // failed / nothing in front) and writes min-median-max of s_dist, s_distOpaque, hitDist and the transparency map,
   // plus a character map of the cover. It exists to PROVE which branch decides the pixels of a ball under a see-through
   // part in a real run; it changes nothing of what is drawn.
   static const char* const regPath = std::getenv("PLAY2D_REGISTRO_PALLA");
   static FILE* regOut = nullptr;
   static int regLines = 0;
   static std::map<std::pair<size_t, int>, Vertex3Ds> regLastPos;
   const bool reg = regPath != nullptr;
   if (reg && !regOut)
   {
      regOut = fopen(regPath, "w");
      if (regOut)
         fprintf(regOut, "# Play2D R17F proof register (PLAY2D_REGISTRO_PALLA): one block per ball position\n"
                         "# rami: tavolo = s_dist < hitDist, trasp_t = see-through with t applied, distop = the\n"
                         "# s_distOpaque >= hitDist check failed, trasp0/trasp255 = table in front but the map says\n"
                         "# hidden/nothing, niente = s_dist >= hitDist (nothing in front); valori in unita' tavolo\n");
   }
   std::vector<float> regDist, regOpa, regHit, regTrap; // only filled when the register is on
   std::vector<uint8_t> regCover;
   int regTavolo = 0, regTraspT = 0, regDistOp = 0, regTrasp0 = 0, regTrasp255 = 0, regNiente = 0;
   int posaCoperti = 0; // R21A: pixels of the ball disc hidden by a POSE of a moving part in this frame
   std::vector<std::string> regGrid, regCovGrid;
   for (int y = 0; y < h; y++)
   {
      const double Y = 1.0 - ((double)(y0 + y) + 0.5) / (double)H * 2.0;
      std::string regRiga, regCovRiga;
      for (int x = 0; x < w; x++)
      {
         const double X = ((double)(x0 + x) + 0.5) / (double)W * 2.0 - 1.0;
         double q[4];
         for (int k = 0; k < 4; k++)
            q[k] = X * m[k] + Y * m[4 + k] + s_zNear * m[8 + k] + m[12 + k];
         const double d[3] = { q[0] / q[3] - s_cam[0], q[1] / q[3] - s_cam[1], q[2] / q[3] - s_cam[2] };
         const double len = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
         uint8_t& c = hit[y * PATCH + x];
         c = 0;
         if (len <= 0.0)
         {
            if (reg)
            {
               regRiga += ' ';
               regCovRiga += ' ';
            }
            continue;
         }
         const double b = (oc[0] * d[0] + oc[1] * d[1] + oc[2] * d[2]) / len;
         // Only the REAL ball hides anything: the grown radius of the old cover is left here for its diagnostic column only
         const double discReal = b * b - (oc2 - rr * rr);
         if (discReal <= 0.0)
         {
            if (reg)
            {
               regRiga += ' ';
               regCovRiga += ' ';
            }
            continue; // the ray misses the ball: nothing of the ball is here
         }
         nDisc++;
         if (b * b - (oc2 - rc * rc) > 0.0)
            nDiscGrown++;
         const size_t i = (size_t)(y0 + y) * W + (x0 + x);
         const double hitDist = b - sqrt(discReal) - 0.5;
         traspHit[y * PATCH + x] = 0;
         const int traspI = s_trasp.empty() ? -1 : (int)s_trasp[i];
         const double dopI = s_distOpaque.empty() ? -1.0 : (double)s_distOpaque[i];
         char regCar = '?';
         if (dbg)
         {
            const float dv = s_dist[i];
            dMin = std::min(dMin, dv);
            dMax = std::max(dMax, dv);
            dSum += dv;
         }
         if ((double)s_dist[i] < hitDist) // the table is in front of the ball surface
         {
            nBehind++;
            c = 255;
            // A see-through part (plastic, glass ramp) in front of the ball, and the opaque table behind the ball: the ball
            // shows through it as in VPX, at (1 - opacity) of the part (transparency map of the bake).
            // PLAY2D_TRASP_NASCOSTA / R17B photo test: the same photos are taken with the see-through parts ignored
            // ("all'aperto", the reference the checker divides by); R17B takes the four photos in ONE run, so this flag is
            // toggled by FotoPallina instead of being fixed from the environment.
            const bool soloTrasp = !s_trasp.empty() && s_trasp[i] > 0 && s_trasp[i] < 255 && (double)s_distOpaque[i] >= hitDist;
            const bool vediTrasp = !s_fotoTraspNascosta && soloTrasp;
            if (vediTrasp)
            {
               // R17H (07/12/2026): under a see-through part the ball is OPAQUE, exactly as in VPX: the opaque ball is drawn
               // first and the plastic is blended over it, so the ball covers the table behind itself. The alpha is therefore
               // the one of the ball image (cover 0), NOT (1 - t) as in R17B; what the plastic does to the colour goes into
               // the colour itself, t·B + V (see the per-pixel loop below).
               c = 0;
               traspHit[y * PATCH + x] = 1;
            }
            if (s_fotoTraspNascosta && soloTrasp)
            {
               // R17G (07/12/2026): photo mode "all'aperto". With the see-through parts ignored the reference photo must
               // show the WHOLE ball (cover 0, as if the part were not there), which is what the checker divides by.
               // Cover 255 hid the ball instead, so the reference was a sliver of ball and the measured ratio v was
               // meaningless (R17F: 0.66 / 0.87 instead of ~0.30). Where an OPAQUE surface is in front the ball stays
               // hidden (that branch is untouched).
               c = 0;
               traspHit[y * PATCH + x] = 0;
               regCar = 'N'; // R17F/R17G: the photo mode skips the see-through veil on purpose (O1/O0)
            }
            else if (vediTrasp)
               regCar = 't';
            else if (s_trasp.empty() || s_trasp[i] == 255)
               regCar = '2';
            else if (s_trasp[i] == 0)
               regCar = '0';
            else
               regCar = 'f'; // see-through part in front but the opaque table is in front of the ball too
            if (!s_fotoTraspNascosta)
            {
               if (regCar == 't')
                  regTraspT++;
               else if (regCar == 'f')
                  regDistOp++;
               else if (regCar == '0')
                  regTrasp0++;
               else
                  regTrasp255++;
            }
            regTavolo += !s_fotoTraspNascosta;
         }
         else
         {
            regNiente += !s_fotoTraspNascosta;
            regCar = '.';
         }
         if (reg)
         {
            regDist.push_back((float)s_dist[i]);
            regOpa.push_back((float)dopI);
            regHit.push_back((float)hitDist);
            regTrap.push_back((float)traspI);
            regCover.push_back(c);
            regRiga += regCar;
            regCovRiga += "0123456789abcdef"[c >> 4];
         }
      }
      if (reg)
      {
         regGrid.push_back(regRiga);
         regCovGrid.push_back(regCovRiga);
      }
   }
   // R17F proof register: one block per ball position and mode (the photo test calls this function four times per
   // point: C1/C0 with the see-through veil, O1/O0 without it). The alpha grid is the alpha of the ball pixel that is
   // really drawn (0 = the ball is not drawn at all), so it can be compared with the photos.
   auto regReport = [&](const char* const esito, const std::vector<std::string>* const alfaGrid)
   {
      if (!reg || !regOut || regLines >= 4000 || regDist.empty())
         return;
      const auto key = std::make_pair(idx, s_fotoTraspNascosta ? 1 : 0);
      const auto it = regLastPos.find(key);
      if (it != regLastPos.end() && sqrf(it->second.x - p.x) + sqrf(it->second.y - p.y) + sqrf(it->second.z - p.z) < 0.25f)
         return;
      regLastPos[key] = p;
      regLines++;
      std::vector<float> dSort(regDist), oSort(regOpa), hSort(regHit), tSort(regTrap);
      std::sort(dSort.begin(), dSort.end());
      std::sort(oSort.begin(), oSort.end());
      std::sort(hSort.begin(), hSort.end());
      std::sort(tSort.begin(), tSort.end());
      const size_t n = dSort.size(), q25 = n / 4, q50 = n / 2, q75 = n * 3 / 4;
      fprintf(regOut,
         "palla %zu in %.2f %.2f %.2f r %.2f, modo %s, esito %s, schermo ND C %.4f %.4f rx %.4f ry %.4f, riquadro %d %d %d %d\n"
         "  disco %d px: tavolo davanti %d (trasp_t %d, distop_fallita %d, trasp0 %d, trasp255 %d), niente davanti %d, posa davanti %d\n"
         "  s_dist     min %.2f p25 %.2f med %.2f p75 %.2f max %.2f\n"
         "  s_distOpaque min %.2f p25 %.2f med %.2f p75 %.2f max %.2f\n"
         "  hitDist    min %.2f p25 %.2f med %.2f p75 %.2f max %.2f\n"
         "  trasp      min %.0f p25 %.0f med %.0f p75 %.0f max %.0f\n",
         idx, p.x, p.y, p.z, r, s_fotoTraspNascosta ? "senza velo (O1/O0)" : "con velo (C1/C0)", esito, c.x, c.y, rx, ry, x0, y0, w, h, (int)n,
         regTavolo, regTraspT, regDistOp, regTrasp0, regTrasp255, regNiente, posaCoperti, dSort[0], dSort[q25], dSort[q50], dSort[q75], dSort.back(), oSort[0], oSort[q25],
         oSort[q50], oSort[q75], oSort.back(), hSort[0], hSort[q25], hSort[q50], hSort[q75], hSort.back(), tSort[0], tSort[q25], tSort[q50], tSort[q75], tSort.back());
      for (size_t k = 0; k < regGrid.size(); k++)
      {
         fprintf(regOut, "  %s | %s", regGrid[k].c_str(), regCovGrid[k].c_str());
         if (alfaGrid && k < alfaGrid->size())
            fprintf(regOut, " | %s", (*alfaGrid)[k].c_str());
         fprintf(regOut, "\n");
      }
      fprintf(regOut, "  rami: '.' niente davanti, 't' trasparente con t, '0' trasp=0, '2' trasp=255, 'f' distOpaque fallita, 'N' velo saltato dal modo foto; cover/16 | alfa disegnata/16\n");
      fflush(regOut);
   };

   // Coherence check (R16U, decision of the technical director): the pixels of the ball disc found by the rays must match the
   // disc we project for the ball image. If less than HALF of it is found, the ray geometry is not trustworthy (that is what
   // single precision did with the camera at ~1.4e5 units: disc collapsed to a few pixels, ball left visible through the
   // table). Then one line goes to the log (only every now and then, not every frame) and the WHOLE projected disc is
   // covered: a ball hidden a bit too much is far better than a ball shown through the table.
   const double rPixPalla = (double)rx * 0.5 * (double)W; // radius of the ball as it is drawn, in baked pixels
   bool coerente = true; // the ray geometry was found trustworthy (no whole-disc cover)
   if ((double)nDisc < 0.5 * M_PI * rPixPalla * rPixPalla)
   {
      static int s_cohUltimo = -1000;
      if ((int)s_coverFrame - s_cohUltimo >= 120) // about once every two seconds
      {
         s_cohUltimo = (int)s_coverFrame;
         PLOGW << "Play2D: ball " << idx << " at " << p.x << ' ' << p.y << ' ' << p.z << ": ball disc found by the rays " << nDisc
               << " px, projected disc " << (int)(M_PI * rPixPalla * rPixPalla) << " px (radius " << rPixPalla
               << "): ray geometry not trustworthy, the whole projected disc is covered";
      }
      const double cxp = ((double)c.x + 1.0) * 0.5 * (double)W, cyp = (1.0 - (double)c.y) * 0.5 * (double)H;
      for (int y = 0; y < h; y++)
         for (int x = 0; x < w; x++)
         {
            const double dx = (double)(x0 + x) - cxp, dy = (double)(y0 + y) - cyp;
            if (dx * dx + dy * dy <= rPixPalla * rPixPalla)
               hit[y * PATCH + x] = 255;
         }
      coerente = false; // R16X_2: the whole disc is covered by the safety check, so the ball cannot go the normal road
   }
   // R21A (08/12/2026): the parts the game registry MOVES are kept out of the static prepass, so they are missing from
   // distanza.bin and the ball would be drawn over them as if nothing were in front of it (owner's defect: the ball of the
   // crocodile kicker drawn on top of the ramp). Every pose drawn in THIS frame carries the depth of that very pose, on the
   // rectangle of its image (play2d.json «prof»), so the ball is hidden behind an opaque pose exactly as behind a part at
   // rest. A see-through pose leaves the ball visible, as the parts at rest do: its measured transmission and the colour of
   // the plastic are not baked per pose (declared limit: the ball keeps its own colour, it is never hidden). Nothing here
   // knows a table or a part name (D-029): the poses come from the package, the active one from the game itself.
   for (const SpritePart& sp : s_parts)
   {
      bool conProf = false;
      for (const Frame& f : sp.frames)
         conProf = conProf || f.haProf;
      if (!conProf)
         continue;
      const Frame* const pf = ScriptPartFrame(sp); // the pose drawn in THIS frame (the same one DrawScriptParts draws)
      if (!pf || !pf->haProf || pf->opacita < 0.999f || pf->w <= 0.f || pf->h <= 0.f)
         continue;
      const int fx0 = (int)lroundf(pf->x), fy0 = (int)lroundf(pf->y), fw = (int)lroundf(pf->w), fh = (int)lroundf(pf->h);
      const int ax0 = std::max(x0, fx0), ax1 = std::min(x0 + w, fx0 + fw);
      const int ay0 = std::max(y0, fy0), ay1 = std::min(y0 + h, fy0 + fh);
      if (fw <= 0 || fh <= 0 || ax1 <= ax0 || ay1 <= ay0)
         continue; // the pose does not cross the ball: nothing to read, nothing to pay
      const uint16_t* const mappa = PoseDepth(pf->profFile, fw * fh);
      if (!mappa)
         continue;
      for (int y = ay0; y < ay1; y++)
         for (int x = ax0; x < ax1; x++)
         {
            const uint16_t v = mappa[(size_t)(y - fy0) * fw + (x - fx0)];
            if (!v)
               continue; // the pose does not cover this pixel
            const double Xp = ((double)x + 0.5) / (double)W * 2.0 - 1.0, Yp = 1.0 - ((double)y + 0.5) / (double)H * 2.0;
            double qp[4];
            for (int k = 0; k < 4; k++)
               qp[k] = Xp * m[k] + Yp * m[4 + k] + s_zNear * m[8 + k] + m[12 + k];
            const double dp[3] = { qp[0] / qp[3] - s_cam[0], qp[1] / qp[3] - s_cam[1], qp[2] / qp[3] - s_cam[2] };
            const double lp = sqrt(dp[0] * dp[0] + dp[1] * dp[1] + dp[2] * dp[2]);
            if (lp <= 0.0)
               continue;
            const double bp = (oc[0] * dp[0] + oc[1] * dp[1] + oc[2] * dp[2]) / lp;
            const double disc = bp * bp - (oc2 - rr * rr);
            if (disc <= 0.0)
               continue; // this pixel is not on the ball
            const double hitPosa = bp - sqrt(disc) - 0.5;
            const double distPosa = (double)pf->profBase - (double)v * (double)pf->profScala;
            if (distPosa < hitPosa)
            {
               hit[(size_t)(y - y0) * PATCH + (x - x0)] = 255; // the pose is in front of the ball: hidden, as in VPX
               posaCoperti++;
            }
         }
   }
   // R16X_1b (2026-12-06, technical director: +0.16 ms of render CPU with 16 balls, limit +0.1): when the table is in front of
   // NO pixel of this ball there is nothing to mask, and sampling the ball image on the CPU plus uploading the texture costs
   // time for nothing. The ball goes the normal road then (one quad of the atlas, no CPU sampling, no texture upload).
   if (nBehind == 0 && coerente && posaCoperti == 0)
   {
      DrawBall(rd, mvp, ball);
      report(false, 0);
      regReport("palla disegnata intera, niente davanti", nullptr);
      return;
   }
   if (s_covers.size() <= idx)
      s_covers.resize(idx + 1);
   Cover& cv = s_covers[idx];
   std::shared_ptr<BaseTexture>& tex = cv.tex[s_coverFrame % COVER_RING];
   if (cv.pixels.empty())
      cv.pixels.assign((size_t)PATCH * PATCH * 4, 0);
   if (!tex)
      tex = BaseTexture::Create(PATCH, PATCH, BaseTexture::SRGBA);
   // Per pixel: the ball image place it has in DrawBall (u0..u1, v0..v1 over the projected rectangle), color as it is, alpha
   // scaled by (1 - cover). With cover 0 the ball comes out exactly as DrawBall drew it; with cover 255 nothing of it is left.
   const double pw = (double)img->w, ph = (double)img->h;
   int nascosti = 0, visibili = 0;
   std::vector<std::string> regAlfaGrid; // R17F: alpha of the ball pixel really drawn
   for (int y = 0; y < h; y++)
   {
      const double Y = 1.0 - ((double)(y0 + y) + 0.5) / (double)H * 2.0;
      const double ty = ((double)c.y + (double)ry - Y) / (2.0 * (double)ry); // 0 = top row of the ball image
      const double fy = ((double)v0 + ty * ((double)v1 - (double)v0)) * ph - 0.5;
      std::string regAlfaRiga;
      for (int x = 0; x < w; x++)
      {
         uint8_t* const o = &cv.pixels[((size_t)y * PATCH + x) * 4];
         const uint8_t cov = hit[y * PATCH + x];
         nascosti += cov > 0 ? 1 : 0;
         if (cov >= 255) // fully hidden: nothing of the ball is drawn here
         {
            o[0] = o[1] = o[2] = o[3] = 0;
            if (reg)
               regAlfaRiga += '0';
            continue;
         }
         const double X = ((double)(x0 + x) + 0.5) / (double)W * 2.0 - 1.0;
         const double tx = (X - ((double)c.x - (double)rx)) / (2.0 * (double)rx);
         const double fx = ((double)u0 + tx * ((double)u1 - (double)u0)) * pw - 0.5;
         float s[4];
         SampleBilinear(*img, fx, fy, s);
         if (traspHit[y * PATCH + x] && s_plasticaPiu.px && s_plasticaMeno.px)
         {
            // R17H (07/12/2026): VPX draws pixel = t·B + (1 - t)·P, where the opaque ball B covers the table T and the
            // see-through part P (transmission t) is blended over it. The bake without the ball is C0 = t·T + (1 - t)·P, so
            // the colour of the plastic is V = C0 - t·T and the ball pixel is t·B + V. The ball is drawn with the alpha of
            // its own image (cover 0 above), so what is behind it cannot show through: the table under the plastic is not
            // visible through the ball any more. t is trasparenza.bin / 254, the same map the bake used for V.
            const size_t ib = (size_t)(y0 + y) * W + (size_t)(x0 + x);
            const float t = std::clamp((float)s_trasp[ib] / 254.f, 0.f, 1.f);
            float dp[4], dm[4];
            const double bx = (double)(x0 + x) + 0.5, by = (double)(y0 + y) + 0.5;
            SampleBilinear(s_plasticaPiu, bx, by, dp);
            SampleBilinear(s_plasticaMeno, bx, by, dm);
            s[0] = s[0] * t + dp[0] - dm[0];
            s[1] = s[1] * t + dp[1] - dm[1];
            s[2] = s[2] * t + dp[2] - dm[2];
         }
         o[0] = (uint8_t)std::clamp((int)lroundf(s[0]), 0, 255);
         o[1] = (uint8_t)std::clamp((int)lroundf(s[1]), 0, 255);
         o[2] = (uint8_t)std::clamp((int)lroundf(s[2]), 0, 255);
         o[3] = (uint8_t)std::clamp((int)lroundf(s[3] * (float)(255 - cov) / 255.f), 0, 255);
         visibili += o[3] > 0 ? 1 : 0;
         if (reg)
            regAlfaRiga += "0123456789abcdef"[o[3] >> 4];
      }
      if (reg)
         regAlfaGrid.push_back(regAlfaRiga);
   }
   if (visibili == 0) // nothing of the ball can be seen: no quad to draw
   {
      report(false, nascosti);
      regReport("nessun pixel disegnato (alpha 0 su tutto il disco)", &regAlfaGrid);
      return;
   }
   BaseTexture::Update(tex, PATCH, PATCH, BaseTexture::SRGBA, cv.pixels.data());
   rd->m_texMan.SetDirty(tex.get());
   Layer l;
   l.sampler = rd->m_texMan.LoadTexture(tex.get(), true);
   if (dbg)
      report(l.sampler != nullptr, nascosti);
   DrawQuad(rd, l, (float)x0 / (float)W * 2.f - 1.f, 1.f - (float)(y0 + h) / (float)H * 2.f, (float)(x0 + w) / (float)W * 2.f - 1.f, 1.f - (float)y0 / (float)H * 2.f,
      0.f, 0.f, (float)w / (float)PATCH, (float)h / (float)PATCH, MT_PALLE); // drawn only because of a ball
   regReport("palla disegnata a pezzi con la copertura", &regAlfaGrid);
}

// Plain colored quad in clip space (no texture)
static void DrawRect(RenderDevice* rd, float x0, float y0, float x1, float y1, const vec4& color)
{
   const Vertex3D_NoTex2 v[4] = {
      { x1, y1, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f },
      { x0, y1, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f },
      { x1, y0, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f },
      { x0, y0, 0.f, 0.f, 0.f, 1.f, 0.f, 1.f } };
   Shader* const sh = rd->m_DMDShader;
   sh->SetVector(ShaderUniform::vColor_Intensity, &color);
   sh->SetTechnique(ShaderTechnique::basic_noDMD_notex);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   rd->DrawTexturedQuad(sh, v, true, NextDepth());
}

// Tiny FPS counter: 7 segment digits made of plain quads (almost free to draw)
// R21C (08/12/2026): the number is the frames the DISPLAY shows (FramesShown), not the frames Play2D draws. On the Redmi of
// 07/12 the phone was showing 30 (dumpsys SurfaceFlinger --latency: one presentation every 33,41 ms) while the game drew 60
// and this counter said 60, because it counted its own calls.
static void DrawFPS(RenderDevice* rd, const RenderTarget* out)
{
   const int s_fps = (int)lround(FramesShown::ShownFps());
   // Segments: a(top) b(top right) c(bottom right) d(bottom) e(bottom left) f(top left) g(middle)
   static const unsigned char seg[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };
   const float px = 2.f / (float)out->GetWidth(), py = 2.f / (float)out->GetHeight(); // one pixel in clip space
   // Size relative to the output width, so it reads the same on a phone and on a PC window
   const float k = (float)out->GetWidth() / 450.f;
   const float w = 14.f * k * px, h = 26.f * k * py, t = 3.5f * k * px, ty = 3.5f * k * py, gap = 6.f * k * px;
   const vec4 color = s_fps >= 55 ? vec4(0.f, 1.f, 0.f, 1.f) : s_fps >= 30 ? vec4(1.f, 0.8f, 0.f, 1.f) : vec4(1.f, 0.f, 0.f, 1.f);
   const string txt = std::to_string(std::min(s_fps, 999));
   // Top right corner of the table area (below the band), away from the phone status bar and camera
   float x = 1.f - (float)txt.size() * (w + gap) - 14.f * k * px;
   const float band = RenderView::GetPlayfieldTopBand(g_pplayer->m_ptable);
   const float top = 1.f - 2.f * band - 10.f * k * py;
   DrawRect(rd, x - 6.f * px, top - h - 6.f * py, x + (float)txt.size() * (w + gap) + 2.f * px, top + 6.f * py, vec4(0.f, 0.f, 0.f, 0.6f));
   for (char ch : txt)
   {
      const unsigned char m = seg[ch - '0'];
      const float l = x, r = x + w, yt = top, ym = top - h * 0.5f, yb = top - h;
      if (m & 0x01) DrawRect(rd, l, yt - ty, r, yt, color);
      if (m & 0x02) DrawRect(rd, r - t, ym, r, yt, color);
      if (m & 0x04) DrawRect(rd, r - t, yb, r, ym, color);
      if (m & 0x08) DrawRect(rd, l, yb, r, yb + ty, color);
      if (m & 0x10) DrawRect(rd, l, yb, l + t, ym, color);
      if (m & 0x20) DrawRect(rd, l, ym, l + t, yt, color);
      if (m & 0x40) DrawRect(rd, l, ym - ty * 0.5f, r, ym + ty * 0.5f, color);
      x += w + gap;
   }
}

// Baked moving parts: the frame closest to the current physical state of each part
// Flipper on a raised level (its playfield surface) above a ball passing under it, close to it on the table
static bool FlipperAboveBall(Flipper* flipper)
{
   const float base = g_pplayer->m_ptable->GetSurfaceHeight(flipper->m_d.m_szSurface, flipper->m_d.m_Center.x, flipper->m_d.m_Center.y);
   if (base < 10.f)
      return false; // flipper on the main playfield: balls are never under it
   for (Ball* ball : g_pplayer->m_vball)
   {
      const vec3& p = ball->GetPosition();
      const float dx = p.x - flipper->m_d.m_Center.x, dy = p.y - flipper->m_d.m_Center.y;
      if (ball->m_d.m_visible && p.z + ball->GetRadius() < base + 1.f && dx * dx + dy * dy < 400.f * 400.f)
         return true;
   }
   return false;
}

static bool IsState(const string& kind) { return kind == "bumper" || kind == "bersaglio" || kind == "lanciatore" || kind == "trigger"; }

// Current state of a part drawn by state (bumper ring, target movement, plunger position)
static float PartState(const SpritePart& sp)
{
   switch (sp.part->GetItemType())
   {
   case eItemBumper:
   {
      const BumperHitCircle* const hc = static_cast<Bumper*>(sp.part)->GetHitCircle();
      return hc ? hc->m_bumperanim_ringAnimOffset : 0.f;
   }
   case eItemHitTarget: return static_cast<HitTarget*>(sp.part)->GetAnimOffset();
   case eItemTrigger: return static_cast<Trigger*>(sp.part)->GetAnimOffset();
   case eItemPlunger:
   {
      const HitPlunger* const hp = static_cast<Plunger*>(sp.part)->GetHitPlunger();
      return hp ? hp->m_plungerMover.m_pos : 0.f;
   }
   default: return 0.f;
   }
}

// A part drawn by state hides a ball that is behind it (farther from the eye) and overlaps it on screen: then it is
// drawn after the balls (parts at rest used to be in the distance map; these move, so they are sorted against each ball)
static bool StatePartOverBall(const SpritePart& sp, const ModelViewProj& mvp)
{
   Vertex3Ds a;
   const PinTable* const t = g_pplayer->m_ptable;
   switch (sp.part->GetItemType())
   {
   case eItemBumper:
   {
      const Bumper* const b = static_cast<Bumper*>(sp.part);
      a = Vertex3Ds(b->m_d.m_vCenter.x, b->m_d.m_vCenter.y, t->GetSurfaceHeight(b->m_d.m_szSurface, b->m_d.m_vCenter.x, b->m_d.m_vCenter.y) + 25.f);
      break;
   }
   case eItemHitTarget:
   {
      const HitTarget* const ht = static_cast<HitTarget*>(sp.part);
      a = Vertex3Ds(ht->m_d.m_vPosition.x, ht->m_d.m_vPosition.y, ht->m_d.m_vPosition.z + 25.f);
      break;
   }
   case eItemPlunger:
   {
      const Plunger* const pl = static_cast<Plunger*>(sp.part);
      a = Vertex3Ds(pl->m_d.m_v.x, pl->m_d.m_v.y - pl->m_d.m_stroke, t->GetSurfaceHeight(pl->m_d.m_szSurface, pl->m_d.m_v.x, pl->m_d.m_v.y) + 25.f);
      break;
   }
   default: return false;
   }
   float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f; // screen rectangle of the part (baked pixels), all its frames
   for (const Frame& f : sp.frames)
      if (f.w > 0.f)
      {
         x0 = std::min(x0, f.x);
         y0 = std::min(y0, f.y);
         x1 = std::max(x1, f.x + f.w);
         y1 = std::max(y1, f.y + f.h);
      }
   const float da = sqrtf(sqrf((float)(a.x - s_cam[0])) + sqrf((float)(a.y - s_cam[1])) + sqrf((float)(a.z - s_cam[2])));
   for (Ball* ball : g_pplayer->m_vball)
   {
      if (!ball->m_d.m_visible)
         continue;
      const vec3& p = ball->GetPosition();
      float cx, cy, rx;
      ProjectBall(mvp, p, ball->GetRadius(), cx, cy, rx);
      const float bx = (cx + 1.f) * 0.5f * s_bakedW, by = (1.f - cy) * 0.5f * s_bakedH, br = rx * 0.5f * s_bakedW;
      if (bx + br < x0 || bx - br > x1 || by + br < y0 || by - br > y1)
         continue;
      const float db = sqrtf(sqrf((float)(p.x - s_cam[0])) + sqrf((float)(p.y - s_cam[1])) + sqrf((float)(p.z - s_cam[2])));
      if (db > da)
         return true;
   }
   return false;
}

// R22B (08/12/2026): the pieces drawn over the static table are drawn TOGETHER, in the order VPX shows them, instead of
// in the fixed order of two passes (first the pieces the table script moves, then the pieces drawn by state). On the
// Mandalorian the metal ring of a bumper (kind «bumper») was drawn over the orange disc of the script («cup1» / «cup2»,
// kind «registro»), while in VPX the disc stands above the bumper and covers it: VPX compares the heights pixel by pixel
// (depth buffer on opaque parts) with no idea of which pass a piece belongs to. Here every piece is measured with the
// camera of the bake, so the pieces are drawn from the farthest to the nearest and a tie keeps the order of the bake
// (the order of s_parts, which is the order this code has always used).
struct Pezzo2D
{
   const SpritePart* sp;
   const Frame* f;
   float valore = 0.f; // the value that moves the piece (spinners, gates, ring of a bumper)
   double profondita = 0.0;
   bool trasparente = false; // drawn in the transparent pass of VPX: stays out of the sorting (see PezzoTrasparente)
};

// R22B (08/12/2026): a piece VPX draws in the TRANSPARENT pass, or that ADDS light, must not be sorted with the opaque
// ones. Such a piece does not occlude what is under it and it WRITES the alpha of the target, which the additive halos
// of Play2D read (R21B: SRCBLEND = DST_ALPHA draws the glow only where the target is opaque). VPX has the same split
// (RenderPass.cpp: the opaque parts first, the transparent ones after), so here a flasher (always transparent in VPX) and
// a primitive with an alpha below 100 are kept out of the sorting and drawn last, in the order of the bake.
static bool PezzoTrasparente(const IEditable* const parte)
{
   switch (parte->GetItemType())
   {
   case eItemFlasher: return true;
   case eItemPrimitive: return static_cast<const Primitive*>(parte)->m_d.m_alpha < 100.f;
   default: return false;
   }
}

// Depth of a point of the table along the axis of the bake camera: the w of the projection, which is the distance from
// the eye (bigger = farther). In double because the camera sits very far away (z ~ 132304 on the Mandalorian, where a
// float steps by 0.008 VPU) and the same matrix is the one the ball is placed with (s_vp).
static double ProfonditaPunto(const double x, const double y, const double z)
{
   if (!s_haveVP)
      return 0.0;
   return x * s_vp[3] + y * s_vp[7] + z * s_vp[11] + s_vp[15];
}

// Quota (z) of the TOP of a part, read from the data of the engine itself: a primitive is centred on its position and
// scaled by m_vSize (Primitive::RecalculateMatrices), a bumper rises from its surface to surface + heightScale (the ring
// and the skirt of bumper.cpp), the parts that stand on a surface (spinner, gate, rubber, ramp, surface, flasher) rise by
// their own height. A type with no height is taken as lying on the surface of the table.
static float QuotaPezzo(const IEditable* const parte, const float x, const float y)
{
   const PinTable* const t = g_pplayer->m_ptable;
   if (t == nullptr)
      return 0.f;
   auto superficie = [t, x, y](const string& sz) { return t->GetSurfaceHeight(sz, x, y); };
   switch (parte->GetItemType())
   {
   case eItemPrimitive:
   {
      const Primitive* const pr = static_cast<const Primitive*>(parte);
      return pr->m_d.m_vPosition.z + 0.5f * pr->m_d.m_vSize.z;
   }
   case eItemBumper:
   {
      const Bumper* const b = static_cast<const Bumper*>(parte);
      return superficie(b->m_d.m_szSurface) + b->m_d.m_heightScale;
   }
   case eItemHitTarget:
   {
      const HitTarget* const ht = static_cast<const HitTarget*>(parte);
      return ht->m_d.m_vPosition.z + 0.5f * ht->m_d.m_vSize.z;
   }
   case eItemLight: return superficie(static_cast<const Light*>(parte)->m_d.m_szSurface);
   case eItemTrigger: return superficie(static_cast<const Trigger*>(parte)->m_d.m_szSurface);
   case eItemPlunger: return superficie(static_cast<const Plunger*>(parte)->m_d.m_szSurface);
   case eItemSpinner:
   {
      const Spinner* const spn = static_cast<const Spinner*>(parte);
      return superficie(spn->m_d.m_szSurface) + spn->m_d.m_height;
   }
   case eItemGate:
   {
      const Gate* const g = static_cast<const Gate*>(parte);
      return superficie(g->m_d.m_szSurface) + g->m_d.m_height;
   }
   case eItemFlasher: return static_cast<const Flasher*>(parte)->m_d.m_height;
   case eItemRubber: return static_cast<const Rubber*>(parte)->m_d.m_height;
   case eItemRamp:
   {
      const Ramp* const r = static_cast<const Ramp*>(parte);
      return std::max(r->m_d.m_heightbottom, r->m_d.m_heighttop);
   }
   case eItemSurface:
   {
      const Surface* const s = static_cast<const Surface*>(parte);
      return std::max(s->m_d.m_heightbottom, s->m_d.m_heighttop);
   }
   default: return superficie(""s);
   }
}

// Depth of a piece: its top over the centre of the part, which is the point that decides whether VPX draws it over the
// pieces below it. Read live, so a part the script raises or lowers changes place while it moves.
static double ProfonditaPezzo(const SpritePart& sp)
{
   if (!s_haveVP || g_pplayer == nullptr || g_pplayer->m_ptable == nullptr)
      return 0.0;
   const Vertex2D c = sp.part->GetCenter();
   return ProfonditaPunto((double)c.x, (double)c.y, (double)QuotaPezzo(sp.part, c.x, c.y));
}

// One sprite moved by the game (D-030): its four corners (baked pixels) turned around the pivot (flippers) or squeezed
// across the axis (spinners and gates: seen from above the plate gets thinner as it turns, then shows on the other side)
static void DrawMovedSprite(RenderDevice* rd, const Frame& f, float value)
{
   const Layer& l = Page(f);
   if (!l.sampler)
      return;
   const float cx[4] = { f.x + f.w, f.x, f.x + f.w, f.x }, cy[4] = { f.y, f.y, f.y + f.h, f.y + f.h }; // as DrawQuad: TR, TL, BR, BL
   const float uu[4] = { f.u1, f.u0, f.u1, f.u0 }, vv[4] = { f.v0, f.v0, f.v1, f.v1 };
   Vertex3D_NoTex2 v[4];
   float s = 1.f, c = 1.f, k = 1.f;
   if (f.mode == 1)
   {
      const float d = (value - f.value) * f.sense;
      s = sinf(d);
      c = cosf(d);
   }
   else
   {
      const float base = sinf(f.value);
      k = fabsf(base) > 1e-3f ? sinf(value) / base : 1.f;
      if (fabsf(k) < f.smin)
         k = k < 0.f ? -f.smin : f.smin;
   }
   for (int i = 0; i < 4; i++)
   {
      const float dx = cx[i] - f.px, dy = cy[i] - f.py;
      float x, y;
      if (f.mode == 1)
      {
         x = f.px + dx * c - dy * s;
         y = f.py + dx * s + dy * c;
      }
      else
      {
         const float t = dx * f.ax + dy * f.ay, n = -dx * f.ay + dy * f.ax; // along / across the axis
         x = f.px + f.ax * t - f.ay * n * k;
         y = f.py + f.ay * t + f.ax * n * k;
      }
      v[i] = { x / s_bakedW * 2.f - 1.f, 1.f - y / s_bakedH * 2.f, 0.f, 0.f, 0.f, 1.f, uu[i], vv[i] };
   }
   FitVerts(v, 4);
   Shader* const sh = rd->m_DMDShader;
   const vec4 white(1.f, 1.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::vColor_Intensity, &white);
   sh->SetTechnique(ShaderTechnique::basic_noDMD);
   sh->SetTexture(ShaderUniform::tex_sprite, l.sampler, SamplerFilter::SF_BILINEAR, SamplerAddressMode::SA_CLAMP, SamplerAddressMode::SA_CLAMP);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   MisuraQuad(MT_PEZZI, v);
   rd->DrawTexturedQuad(sh, v, true, NextDepth());
}

// R18D (07/12/2026): a bumper used to be shown as hit by squeezing its baked frame by 12 %, adding the frame over itself
// and putting a soft white glow around it (BUMPER_HIT_SQUEEZE / FLASH / GLOW, DrawBumperHit, GlowLayer). None of that exists
// in VPX: a hit moves the ring down and BACK (Bumper::UpdateAnimation) and leans the skirt for 160 ms (Bumper::UpdateSkirt),
// and the bake now holds a pose for each of those states (BumperPoses in Export2D), so the picture of the 2D game is the
// baked one, picked on the live state of VPX (see BumperPoseDistance). The whole effect, its image and its sampler are gone.

// R18D (07/12/2026): how far a baked pose of a bumper is from the state VPX has right now. The state is made of two
// numbers, both animated by the engine itself: the ring offset (m_bumperanim_ringAnimOffset, 0 = ring up, -limit = fully
// down) and the skirt tilt (m_rotx / m_roty in degrees, 5 degrees towards the point the ball hit). Each one is measured in
// units of the step the bake could make (the whole ring travel, the longest tilt baked), so the nearest pose is the one
// whose picture is closest to what VPX is showing. A package baked before R18D has anello = value (the ring) and no tilt,
// which is exactly the old behaviour: there the distance is the old nearest ring offset.
static float BumperPoseDistance(const SpritePart& sp, const Frame& f, const float ring, const float rotx, const float roty)
{
   const Bumper* const b = static_cast<const Bumper*>(sp.part);
   const float limit = std::max(b->m_d.m_ringDropOffset + b->m_d.m_heightScale * 0.5f, 1e-3f);
   float tilt = 0.f;
   for (const Frame& q : sp.frames)
      tilt = std::max(tilt, std::sqrt(q.rotx * q.rotx + q.roty * q.roty));
   if (tilt < 1e-3f)
      tilt = 1.f; // no tilted pose baked: only the ring can be followed
   const float dx = f.rotx - rotx, dy = f.roty - roty;
   return fabsf(f.anello - ring) / limit + std::sqrt(dx * dx + dy * dy) / tilt;
}

// overBalls: second pass after the balls: flippers of a raised level with a ball passing under them, and parts drawn by
// state that are in front of a ball
// flippers: 0 = all parts, 1 = all but flippers, 2 = flippers only (they move over the lit inserts under them)
// R22B: raccolta non nullo = the pieces are COLLECTED instead of drawn, so that the pass over the static table can draw
// them together with the pieces of the script in the order of VPX (see DrawPezziOrdinati)
static void DrawParts(RenderDevice* rd, const ModelViewProj& mvp, bool overBalls = false, int flippers = 0, vector<Pezzo2D>* const raccolta = nullptr)
{
   for (const SpritePart& sp : s_parts)
   {
      float value;
      if (sp.kind == "riposo" || sp.kind == "palla")
         continue; // drawn by DrawRestLayer / DrawBall
      if ((flippers == 1 && sp.kind == "flipper") || (flippers == 2 && sp.kind != "flipper"))
         continue;
      if (IsState(sp.kind))
      {
         if (StatePartOverBall(sp, mvp) != overBalls)
            continue;
      }
      else if (overBalls && (sp.kind != "flipper" || !FlipperAboveBall(static_cast<Flipper*>(sp.part))))
         continue;
      if (sp.kind == "flipper")
      {
         Flipper* const flipper = static_cast<Flipper*>(sp.part);
         HitFlipper* const hf = flipper->GetHitFlipper();
         if (!hf) // Invisible flippers too: their baked images hold the decorations the script moves with them
            continue;
         value = hf->m_flipperMover.m_angleCur;
      }
      else if (sp.kind == "spinner")
      {
         const HitSpinner* const hs = static_cast<Spinner*>(sp.part)->GetHitSpinner();
         if (!hs)
            continue;
         value = hs->m_spinnerMover.m_angle;
      }
      else if (sp.kind == "cancello")
      {
         const HitGate* const hg = static_cast<Gate*>(sp.part)->GetHitGate();
         if (!hg)
            continue;
         value = hg->m_gateMover.m_angle;
      }
      else if (IsState(sp.kind))
         value = PartState(sp);
      else
         continue; // lights are drawn by DrawLights
      // R18D: a bumper is followed on BOTH its numbers (ring and skirt) with the state VPX keeps; every other part on its
      // single value (angle, offset, position)
      float bumperRing = 0.f, bumperRotX = 0.f, bumperRotY = 0.f;
      if (sp.kind == "bumper")
         if (const Bumper* const b = static_cast<const Bumper*>(sp.part))
         {
            if (const BumperHitCircle* const hc = b->GetHitCircle())
               bumperRing = hc->m_bumperanim_ringAnimOffset;
            bumperRotX = b->GetSkirtRotXForExport2D();
            bumperRotY = b->GetSkirtRotYForExport2D();
         }
      // Closest baked pose (spinners turn freely: the distance goes round the circle)
      auto dist = [&sp, value, bumperRing, bumperRotX, bumperRotY](const Frame& f)
      {
         if (sp.kind == "bumper")
            return BumperPoseDistance(sp, f, bumperRing, bumperRotX, bumperRotY);
         float d = fabsf(f.value - value);
         if (sp.kind == "spinner")
         {
            d = fmodf(d, (float)(2.0 * M_PI));
            d = std::min(d, (float)(2.0 * M_PI) - d);
         }
         return d;
      };
      const Frame* best = &sp.frames[0];
      for (const Frame& f : sp.frames)
         if (dist(f) < dist(*best))
            best = &f;
      if (best->w <= 0.f)
         continue; // nothing to show in this state (target dropped)
      if (best->mode)
      {
         // Test only (PLAY2D_PROVA_PEZZI): flippers, spinners and gates swing by themselves, to look at the moved sprites
         static const bool swing = std::getenv("PLAY2D_PROVA_PEZZI") != nullptr;
         if (swing)
         {
            const float w = 0.5f + 0.5f * sinf((float)s_logFrame * 0.05f);
            if (sp.kind == "flipper")
            {
               const HitFlipper* const hf = static_cast<Flipper*>(sp.part)->GetHitFlipper();
               value = hf->m_flipperMover.m_angleStart + (hf->m_flipperMover.m_angleEnd - hf->m_flipperMover.m_angleStart) * w;
            }
            else
               value = (float)s_logFrame * 0.03f;
         }
      }
      if (raccolta) // R22B: not drawn here: DrawPezziOrdinati draws it in the order of VPX
      {
         raccolta->push_back({ &sp, best, value, ProfonditaPezzo(sp), PezzoTrasparente(sp.part) });
         continue;
      }
      if (best->mode)
      {
         DrawMovedSprite(rd, *best, value);
         continue;
      }
      const float x0 = best->x / s_bakedW * 2.f - 1.f, x1 = (best->x + best->w) / s_bakedW * 2.f - 1.f;
      const float yTop = 1.f - best->y / s_bakedH * 2.f, yBot = 1.f - (best->y + best->h) / s_bakedH * 2.f;
      // R18D (07/12/2026): the frame chosen above IS the state of VPX (ring level and skirt tilt), so it is drawn as it
      // was baked: no squeeze, no flash, no glow (they never existed in VPX)
      DrawQuad(rd, Page(*best), x0, yBot, x1, yTop, best->u0, best->v0, best->u1, best->v1);
   }
}

// Live state of a part changed by the table script, read through its script interface (the same properties the script
// writes: Visible, IsDropped, RotX / RotY, Image / ImageA). Only reads, nothing of the script is run here
static bool ReadProp(IEditable* part, const string& name, VARIANT& out)
{
   VariantInit(&out);
   IDispatch* const d = part && part->GetIScriptable() ? part->GetIScriptable()->GetIDispatch() : nullptr;
   if (!d)
      return false;
   const std::wstring w(name.begin(), name.end());
   LPOLESTR n = const_cast<LPOLESTR>(w.c_str());
   DISPID id;
   if (FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return false;
   DISPPARAMS none = { nullptr, nullptr, 0, 0 };
   return SUCCEEDED(d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYGET, &none, &out, nullptr, nullptr));
}
static bool ReadBool(IEditable* part, const string& name, bool def)
{
   VARIANT v;
   if (!ReadProp(part, name, v))
      return def;
   VARIANT r;
   VariantInit(&r);
   const bool b = SUCCEEDED(VariantChangeType(&r, &v, 0, VT_BOOL)) ? V_BOOL(&r) != VARIANT_FALSE : def;
   VariantClear(&v);
   return b;
}
static float ReadFloat(IEditable* part, const string& name, float def)
{
   VARIANT v;
   if (!ReadProp(part, name, v))
      return def;
   VARIANT r;
   VariantInit(&r);
   const float f = SUCCEEDED(VariantChangeType(&r, &v, 0, VT_R4)) ? V_R4(&r) : def;
   VariantClear(&v);
   return f;
}
static string ReadString(IEditable* part, const string& name)
{
   VARIANT v;
   if (!ReadProp(part, name, v) || V_VT(&v) != VT_BSTR || !V_BSTR(&v))
      return string();
   const std::wstring w(V_BSTR(&v));
   VariantClear(&v);
   return string(w.begin(), w.end());
}

static void DrawFrame(RenderDevice* rd, const Frame& f)
{
   if (f.w <= 0.f)
      return;
   DrawQuad(rd, Page(f), f.x / s_bakedW * 2.f - 1.f, 1.f - (f.y + f.h) / s_bakedH * 2.f, (f.x + f.w) / s_bakedW * 2.f - 1.f, 1.f - f.y / s_bakedH * 2.f, f.u0, f.v0, f.u1, f.v1);
}

// Frame that a part changed by the table script shows right now (nullptr = nothing to draw). Only reads the live state of
// the part, through the same properties the script writes (never runs the script)
static const Frame* ScriptPartFrame(const SpritePart& sp)
{
   if (sp.withFlipper || (sp.kind != "script" && sp.kind != "script_rot" && sp.kind != "script_img" && sp.kind != "registro"))
      return nullptr;
   const bool shown = !sp.showHide || (ReadBool(sp.part, "Visible", true) && !ReadBool(sp.part, "IsDropped", false));
   if (sp.kind == "script")
   {
      // a part that also turns or changes image is drawn by those images (one image only)
      for (const SpritePart& q : s_parts)
         if (q.part == sp.part && (q.kind == "script_rot" || q.kind == "script_img" || q.kind == "registro"))
            return nullptr;
      return shown ? &sp.frames.back() : nullptr; // value 1 = shown
   }
   if (!shown)
      return nullptr;
   if (sp.kind == "registro")
   {
      // R18H (07/12/2026): the numeric fields the bake took from the game registry, read live once per frame (the same
      // properties the table script writes). The pose drawn is the one whose values are the closest: every field is measured
      // in its own step, so a height and a rotation of the same part weigh the same, and a turn goes round the circle as
      // the spinners do.
      if (sp.campi.empty() || sp.frames.empty())
         return nullptr;
      auto punteggio = [&sp](const Frame& f)
      {
         float d = 0.f;
         for (const SpritePart::CampoRegistro& c : sp.campi)
         {
            const float vivo = ReadFloat(sp.part, c.nome, c.valori.empty() ? 0.f : c.valori.front());
            const float v = f.posa >= 0 && f.posa < (int)c.valori.size() ? c.valori[f.posa] : vivo;
            float diff = fabsf(vivo - v);
            if (c.angolo)
            {
               diff = fmodf(diff, 360.f);
               diff = std::min(diff, 360.f - diff);
            }
            d += diff / std::max(c.passo, 1e-4f);
         }
         return d;
      };
      const Frame* best = nullptr;
      float bestD = 0.f;
      for (const Frame& f : sp.frames)
      {
         const float d = punteggio(f);
         if (!best || d < bestD)
         {
            best = &f;
            bestD = d;
         }
      }
      // R21K (08/12/2026): a movement smaller than one baked pixel must NOT change the pose. The closest pose alone makes
      // the picture jump between two neighbouring poses (2 px apart) when the live value sits on their boundary: on Pokemon
      // the toy script writes ±0.05 that never reaches 0 in floating point, the value crosses the boundary for ever and the
      // toy trembles on the phone. The pose already drawn is kept until another one is closer by at least half a pose step
      // (one pose step is at most REGISTRO_MAX_STEP_PX = 2 baked pixels, so half a step is at most 1 pixel).
      constexpr float ISTERESI_POSA = 0.5f;
      if (best != nullptr && sp.posaDisegnata >= 0)
         for (const Frame& f : sp.frames)
            if (f.posa == sp.posaDisegnata)
            {
               if (punteggio(f) - bestD <= ISTERESI_POSA)
                  best = &f;
               break;
            }
      sp.posaDisegnata = best != nullptr ? best->posa : -1;
      // R18H: what the game read and which pose it drew (a line every 120 frames, to check the choice on a real run)
      static int s_logRegistro = 0;
      if ((s_logFrame % 120) == 0 && s_logRegistro < 200)
      {
         s_logRegistro++;
         string letto;
         for (const SpritePart::CampoRegistro& c : sp.campi)
            letto += (letto.empty() ? "" : ", ") + c.nome + "=" + std::to_string(ReadFloat(sp.part, c.nome, 0.f));
         PLOGI << "Play2D: registry part '" << sp.part->GetName() << "' live " << letto << " -> pose " << (best ? best->posa : -1);
      }
      return best;
   }
   if (sp.kind == "script_rot")
   {
      const float a = ReadFloat(sp.part, sp.spinProp.empty() ? "RotX"s : sp.spinProp, 0.f);
      const Frame* best = &sp.frames[0];
      auto d = [a](const Frame& f) { const float x = fmodf(fabsf(f.value - a), 360.f); return std::min(x, 360.f - x); };
      for (const Frame& f : sp.frames)
         if (d(f) < d(*best))
            best = &f;
      return best;
   }
   const string cur = sp.imageProp.empty() ? string() : lowerCase(ReadString(sp.part, sp.imageProp));
   const Frame* best = &sp.frames[0];
   for (size_t k = 0; k < sp.images.size(); k++)
      if (lowerCase(sp.images[k]) == cur)
         for (const Frame& f : sp.frames)
            if ((int)lroundf(f.value) == (int)k)
               best = &f;
   return best;
}

// Parts changed by the table script (2026-12-06): until now the 2D game left them out, so slingshot poses, toys, discs
// and reflections shown by the script never appeared. Each one is drawn in its live state: shown / hidden (Visible,
// IsDropped), turned (closest of the 12 baked turns), or with the image the script gave it. Parts baked inside a flipper
// image are drawn with the flipper only. A part moved by the script (TransX…) is drawn where it was baked.
// R16X (2026-12-06): no list of what was drawn is kept any more: the ball is not covered by a patch of the static table, so
// there is nothing to draw again over it (the R16V DrawLiveOverCover is gone).
// R22B (08/12/2026): these pieces are no longer a pass of their own. They are collected together with the pieces drawn
// by state (DrawParts with flippers = 1, see «raccolta») and drawn from the farthest to the nearest with the camera of the
// bake, which is the order VPX gives with its depth buffer: a disc that stands over a bumper covers it, whatever pass the
// two pieces come from. Transparent pieces (flashers, additive halos) stay out of the sorting and are drawn last.
static void DrawPezziOrdinati(RenderDevice* rd, const ModelViewProj& mvp)
{
   vector<Pezzo2D> pezzi;
   pezzi.reserve(s_parts.size());
   for (const SpritePart& sp : s_parts)
   {
      if (sp.kind == "riposo" || sp.kind == "palla" || sp.kind == "flipper")
         continue; // at rest: DrawRestLayer; the ball: DrawBall; the flippers: their own pass, after the lights
      if (const Frame* const f = ScriptPartFrame(sp))
         if (f->w > 0.f)
            pezzi.push_back({ &sp, f, 0.f, ProfonditaPezzo(sp), PezzoTrasparente(sp.part) });
   }
   DrawParts(rd, mvp, false, 1, &pezzi); // the pieces drawn by state, collected instead of drawn
   // Opaque pieces from the farthest to the nearest (so the nearest covers the others); after them the transparent ones
   // in the order of the bake, because they do not occlude and they write the alpha the additive halos read. A tie
   // between two opaque pieces keeps the order of the bake (s_parts), which is the order this code has always used.
   std::stable_sort(pezzi.begin(), pezzi.end(),
      [](const Pezzo2D& a, const Pezzo2D& b)
      {
         if (a.trasparente != b.trasparente)
            return !a.trasparente;
         if (a.trasparente)
            return false; // both transparent: stable_sort keeps the order of the bake
         return a.profondita > b.profondita;
      });
   for (const Pezzo2D& p : pezzi)
   {
      if (p.f->mode)
      {
         DrawMovedSprite(rd, *p.f, p.valore); // spinners and gates: the plate turning, squeezed across its axis
         continue;
      }
      // R21O (08/12/2026): a part the script moves in X / Y / Z is drawn where it IS, not where it was baked
      if (p.sp->mobile && s_haveVP && DrawMovedFrame(rd, *p.sp, *p.f))
         continue;
      DrawFrame(rd, *p.f);
   }
}

// R16X (2026-12-06): the R16V machinery that drew the live parts of the script again over the cover patch of a ball
// (CamDistance, PartCameraDistance, ClipFrame, DrawClippedFrame, DrawLiveOverCover) is gone with the patch itself: the ball is
// now drawn only where it is visible (DrawBallMasked), so nothing the game drew live is erased and nothing has to be drawn
// again.

// Moving parts at rest (bumpers, targets, toys...) baked in one layer, over the static table
static void DrawRestLayer(RenderDevice* rd)
{
   for (const SpritePart& sp : s_parts)
      if (sp.kind == "riposo")
      {
         const Frame& fr = sp.frames[0];
         DrawQuad(rd, Page(fr), fr.x / s_bakedW * 2.f - 1.f, 1.f - (fr.y + fr.h) / s_bakedH * 2.f, (fr.x + fr.w) / s_bakedW * 2.f - 1.f, 1.f - fr.y / s_bakedH * 2.f, fr.u0, fr.v0, fr.u1, fr.v1);
      }
}

// R20D (07/12/2026): a point of the playfield (x, y, height) in baked pixels, with the camera of the bake. It is the very
// projection Play2D uses to place the ball (s_vp, double precision), so a light the table script moves lands where VPX
// draws it. False when the camera is not known or the point falls behind it.
static bool ProiettaBakePixel(const float x, const float y, const float z, double& px, double& py)
{
   if (!s_haveVP)
      return false;
   double q[4];
   for (int k = 0; k < 4; k++)
      q[k] = (double)x * s_vp[k] + (double)y * s_vp[4 + k] + (double)z * s_vp[8 + k] + s_vp[12 + k];
   if (fabs(q[3]) < 1e-12)
      return false;
   px = (q[0] / q[3] + 1.0) * 0.5 * (double)s_bakedW;
   py = (1.0 - q[1] / q[3]) * 0.5 * (double)s_bakedH;
   return true;
}

// R21O (08/12/2026): a part the table script MOVES in X / Y / Z — the primitive properties X, Y, Z (on Pokemon the chosen one
// appears, rises on the elevator, walks between the WildWall walls). Its image is baked at the reference pose «rif» and here
// it is TRANSLATED to the live position with the very projection of the ball (the camera of the bake), exactly as R20D does
// for the moving lights; the SIZE follows the distance of the camera (a part rising towards it grows): the scale is measured
// by projecting the same point at two heights, at the live position and at the reference one, so an orthographic camera
// gives exactly 1 and a perspective one gives the real ratio without any magic number. False when the projection is not
// known (the caller then draws the image where it was baked).
static bool DrawMovedFrame(RenderDevice* rd, const SpritePart& sp, const Frame& f)
{
   const float x = ReadFloat(sp.part, "X", sp.rifX), y = ReadFloat(sp.part, "Y", sp.rifY), z = ReadFloat(sp.part, "Z", sp.rifZ);
   double lx, ly, rx, ry;
   if (!ProiettaBakePixel(x, y, z, lx, ly) || !ProiettaBakePixel(sp.rifX, sp.rifY, sp.rifZ, rx, ry))
      return false;
   double scala = 1.0;
   {
      constexpr float DZ = 10.f; // ten table units: the measure of the pixels per unit at the two heights
      double lz1x, lz1y, rz1x, rz1y;
      if (ProiettaBakePixel(x, y, z + DZ, lz1x, lz1y) && ProiettaBakePixel(sp.rifX, sp.rifY, sp.rifZ + DZ, rz1x, rz1y))
      {
         const double dl = sqrt((lz1x - lx) * (lz1x - lx) + (lz1y - ly) * (lz1y - ly));
         const double dr = sqrt((rz1x - rx) * (rz1x - rx) + (rz1y - ry) * (rz1y - ry));
         if (dl > 1e-6 && dr > 1e-6)
            scala = dl / dr;
      }
   }
   auto px = [&](const double bx) { return lx + (bx - rx) * scala; };
   auto py = [&](const double by) { return ly + (by - ry) * scala; };
   const float x0 = (float)(px(f.x) / s_bakedW * 2.0 - 1.0), x1 = (float)(px(f.x + f.w) / s_bakedW * 2.0 - 1.0);
   const float yTop = (float)(1.0 - py(f.y) / s_bakedH * 2.0), yBot = (float)(1.0 - py(f.y + f.h) / s_bakedH * 2.0);
   DrawQuad(rd, Page(f), x0, yBot, x1, yTop, f.u0, f.v0, f.u1, f.v1);
   return true;
}

// A textured quad with four arbitrary corners (already in clip space) and their texture coordinates
static void DisegnaQuadUV(RenderDevice* rd, const std::shared_ptr<Sampler>& sampler, const Vertex3D_NoTex2* const verts, const vec4& col){

   if (!sampler)
      return;
   Vertex3D_NoTex2 v[4] = { verts[0], verts[1], verts[2], verts[3] };
   FitVerts(v, 4);
   Shader* const sh = rd->m_DMDShader;
   sh->SetVector(ShaderUniform::vColor_Intensity, &col);
   sh->SetTechnique(ShaderTechnique::basic_noDMD);
   sh->SetTexture(ShaderUniform::tex_sprite, sampler, SamplerFilter::SF_BILINEAR, SamplerAddressMode::SA_CLAMP, SamplerAddressMode::SA_CLAMP);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   rd->DrawTexturedQuad(sh, v, true, NextDepth());
}

// Baked lights: additive images, scaled by the current light intensity given by VPX (same sequences, blinks and fades).
// Since R16G3 every light can have a SECOND additive image of the same kind ('luce_alone', the halo of the bloom of VPX
// baked at 1/4 per side: its rectangle in baked pixels is 'scala' times its image in the atlas, see Export2D), drawn right
// after the light itself with the same intensity, so the two add up exactly as the single bloomed image did.
// R21B (08/12/2026): the proof register («Play2D DIAG», [Player] Play2DDiagnostica = 1). One block of lines per second, plus
// a block IMMEDIATELY when a light that tinges changes state or colour, so the event of the table script (the ball coming out
// of the crocodile) is seen at once and not guessed on the second. The FPS are the frames Play2D really drew; the balls, with
// the appearance each one is drawn with; the lights that tinge, with the very numbers DrawLightsPass used (see DiagLuce).
static void Play2DDiag()
{
   static const auto t0 = std::chrono::steady_clock::now();
   static auto tUltimo = t0;
   static int fotogrammi = 0, fotogrammiUltimo = 0;
   static string statoPrecedente;
   fotogrammi++;

   string stato;
   for (const DiagLuce& d : s_diagLuci)
      stato += d.nome + '|' + std::to_string((int)lroundf(d.stato * 100.f)) + '|' + std::to_string(d.colore) + ';';
   const auto adesso = std::chrono::steady_clock::now();
   const double daUltimo = std::chrono::duration<double>(adesso - tUltimo).count();
   const bool cambiato = stato != statoPrecedente;
   if (!cambiato && daUltimo < 1.0)
      return;
   const double fps = (double)(fotogrammi - fotogrammiUltimo) / std::max(daUltimo, 1e-3);
   fotogrammiUltimo = fotogrammi;
   tUltimo = adesso;
   statoPrecedente = stato;
   const double t = std::chrono::duration<double>(adesso - t0).count();

   FramesShown::LogOnce(); // R21C: once, which source the counter of the shown frames is using (display or fallback)
   PLOGI << "Play2D DIAG" << (cambiato ? " EVENTO (una luce che tinge ha cambiato stato o colore)" : "") << ": t " << t << " s, FPS disegnati "
         << fps << ", FPS mostrati " << FramesShown::ShownFps() << ", scartati " << FramesShown::DroppedFps() << ", sconosciuti "
         << FramesShown::UnknownFps() << " (fonte " << FramesShown::SourceName() << ", consegnati " << FramesShown::DeliveredFps()
         << "), schermo " << g_pplayer->m_playfieldWnd->GetRefreshRate() << " Hz, palline " << g_pplayer->m_vball.size();
   for (Ball* const ball : g_pplayer->m_vball)
   {
      const Vertex3Ds& p = ball->GetPosition();
      const Frame* const fr = BallBestFrame(ball);
      const char* const visibile = ball->m_d.m_visible ? "si" : "no";
      if (fr != nullptr)
         PLOGI << "Play2D DIAG   pallina x " << p.x << " y " << p.y << " z " << p.z << ", visibile " << visibile << ", aspetto immagine '"
               << (fr->immagine.empty() ? string("<nessuna>") : fr->immagine) << "' decal '" << fr->decal << "' decal_mode " << fr->decalMode;
      else
         PLOGI << "Play2D DIAG   pallina x " << p.x << " y " << p.y << " z " << p.z << ", visibile " << visibile
               << ", aspetto palla.png (nessuna combinazione cotta per questa posizione)";
   }
   if (s_diagLuci.empty())
      PLOGI << "Play2D DIAG   nessuna luce che tinge disegnata in questo fotogramma";
   for (const DiagLuce& d : s_diagLuci)
   {
      const int c = d.colore, cf = d.coloreFoto;
      PLOGI << "Play2D DIAG   luce '" << d.nome << "' stato " << d.stato << ", colore vivo (" << (c & 255) << "," << ((c >> 8) & 255) << ","
            << ((c >> 16) & 255) << "), intensita " << d.intensita << ", full " << d.full << ", f " << d.f << ", fotogramma colore ("
            << (cf & 255) << "," << ((cf >> 8) & 255) << "," << ((cf >> 16) & 255) << "), haBagliore " << (d.haBagliore ? "si" : "no")
            << ", bagliore " << d.bagW << "x" << d.bagH << ", disegnato " << (d.disegnata ? "si" : "no") << ", pixel (" << d.px << "," << d.py << ")";
   }
}

// R16X (2026-12-06): without the clip rectangle of R16V (removed with the ball cover patch, see DrawBallMasked)
static void DrawLightsPass(RenderDevice* rd)
{
   if (s_atlas.empty())
      return;
   Shader* const sh = rd->m_DMDShader;
   sh->SetTechnique(ShaderTechnique::basic_noDMD);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
   rd->SetRenderState(RenderState::DESTBLEND, RenderState::ONE);
   s_litCount = 0;
   if (s_diag) // R21B: the register of this frame starts empty, it is filled by the loop below
      s_diagLuci.clear();
   // R20D (07/12/2026): once, how many lights have a LIVE intensity different from the one they were cooked with (the table
   // script sets its own intensity on them): they are the lights the old division by the intensity of the .vpx drew too
   // strong. Said once, at the first frame that draws the lights.
   static bool s_contaIntensita = false;
   if (!s_contaIntensita)
   {
      s_contaIntensita = true;
      int cotte = 0, diverse = 0;
      for (SpritePart& sp : s_parts)
      {
         if (sp.kind != "luce")
            continue;
         const Frame* fc = nullptr;
         for (const Frame& f2 : sp.frames)
            if (f2.intensitaCotta > 0.f)
            {
               fc = &f2;
               break;
            }
         if (!fc)
            continue;
         cotte++;
         const Light* const l = static_cast<const Light*>(sp.part);
         if (fabsf(l->m_d.m_intensity * l->m_d.m_intensity_scale - fc->intensitaCotta) > 1e-4f)
            diverse++;
      }
      PLOGI << "Play2D: R20D lights with a cooked intensity: " << cotte << ", with a live intensity different from the cooked one: " << diverse;
      // R20D2 (07/12/2026): the format of the target the game draws into, MEASURED before using the alpha channel for the
      // halo of the lights that tinge: without an alpha channel that halo cannot be recomputed and is left out (no invented
      // second road). The name of the format is in the log either way.
      {
         const RenderTarget* const rt = g_pplayer->m_renderer->GetPrimaryView()->GetOutput();
         const bgfx::TextureFormat::Enum fmt = (bgfx::TextureFormat::Enum)rt->GetCoreColorFormat();
         const string nf = fmt == bgfx::TextureFormat::RGBA8      ? "RGBA8"
                         : fmt == bgfx::TextureFormat::BGRA8      ? "BGRA8"
                         : fmt == bgfx::TextureFormat::RGBA16F    ? "RGBA16F"
                         : fmt == bgfx::TextureFormat::RGBA32F    ? "RGBA32F"
                         : fmt == bgfx::TextureFormat::RGB10A2    ? "RGB10A2"
                                                                  : "code " + std::to_string((int)fmt);
         s_alphaOutput = fmt == bgfx::TextureFormat::RGBA8 || fmt == bgfx::TextureFormat::BGRA8 || fmt == bgfx::TextureFormat::RGBA16F
            || fmt == bgfx::TextureFormat::RGBA32F || fmt == bgfx::TextureFormat::RGB10A2;
         PLOGI << "Play2D: R20D output format " << nf << " (" << rt->GetWidth() << 'x' << rt->GetHeight() << "), alpha channel "
               << (s_alphaOutput ? "present: the halo of the lights that tinge is recomputed" : "MISSING: the halo of the lights that tinge is not drawn");
         if (!s_alphaOutput)
            PLOGE << "Play2D: R20D the target has no alpha channel (" << nf << "): the halo of the lights that tinge cannot be rebuilt";
      }
   }
   for (SpritePart& sp : s_parts)
   {
      if (sp.kind != "luce" && sp.kind != "luce_alone")
         continue;
      // R20D2 (07/12/2026): the bloom halo of a light that TINGES holds the table it was baked on too: declared limit, it is
      // not drawn (the game rebuilds the halo of the light itself, see the «tinge» block below).
      if (sp.kind == "luce_alone" && sp.tinge)
         continue;
      const Light* const light = static_cast<const Light*>(sp.part);
      if (sp.frames.empty())
         continue;
      // R20D (07/12/2026): the bake made one image per colour the game registry saw on this light, so the image drawn is
      // the one of the colour the light has NOW. No image of that exact colour: the nearest one in RGB is drawn, and it is
      // said once in the log (a colour the registry never saw is not a colour the table can show).
      const Frame* pfr = &sp.frames[0];
      if (sp.frames.size() > 1)
      {
         const int vivo = (int)light->m_d.m_color;
         const Frame* vicino = nullptr;
         int distanza = 1 << 30;
         for (const Frame& f : sp.frames)
         {
            if (f.colore < 0)
               continue;
            if (f.colore == vivo)
            {
               vicino = &f;
               distanza = 0;
               break;
            }
            const int dr = ((f.colore & 255) > (vivo & 255) ? (f.colore & 255) - (vivo & 255) : (vivo & 255) - (f.colore & 255));
            const int dg = ((f.colore >> 8 & 255) > (vivo >> 8 & 255) ? (f.colore >> 8 & 255) - (vivo >> 8 & 255) : (vivo >> 8 & 255) - (f.colore >> 8 & 255));
            const int db = ((f.colore >> 16 & 255) > (vivo >> 16 & 255) ? (f.colore >> 16 & 255) - (vivo >> 16 & 255) : (vivo >> 16 & 255) - (f.colore >> 16 & 255));
            const int d = dr + dg + db;
            if (d < distanza)
            {
               distanza = d;
               vicino = &f;
            }
         }
         if (vicino)
            pfr = vicino;
         if (vicino && distanza > 0)
         {
            static std::set<string> gia;
            if (gia.insert(sp.part ? sp.part->GetName() : string("?")).second)
               PLOGI << "Play2D: light '" << (sp.part ? sp.part->GetName() : string("?")) << "' has no image of its colour " << vivo
                     << ", the nearest one (" << vicino->colore << ") is drawn";
         }
      }
      const Frame& fr = *pfr;
      // R20D: the intensity the image was cooked with, when the package says it (the table script may set an intensity that
      // is not the one of the .vpx: dividing by the .vpx one drew the light 20/12 too strong). Without the field: as before.
      const float full = fr.intensitaCotta > 0.f ? fr.intensitaCotta : light->m_d.m_intensity * light->m_d.m_intensity_scale;
      // PLAY2D_LUCI_TUTTE (R16G3) or PLAY2D_TUTTE_ACCESE (R16M, the same name used by the 3D test): every light at full intensity
      static const bool allOn = std::getenv("PLAY2D_LUCI_TUTTE") != nullptr || std::getenv("PLAY2D_TUTTE_ACCESE") != nullptr;
      // R20D2 TEST (PLAY2D_PROVA_ALONE): the lights that tinge are drawn ON even though every other light is off (FotoPallina
      // holds them at the baked intensity and at the colour/position of the test): nothing of this runs without the variable.
      const bool provaAlone = sp.tinge && std::getenv("PLAY2D_PROVA_ALONE") != nullptr;
      const float f = provaAlone ? 1.f : allOn ? 1.f : full > 0.f ? std::min(light->m_currentIntensity / full, 1.f) : 0.f;
      // R21B: the proof register takes the numbers of this very light HERE, before the drawing decides, so that also the
      // light that is NOT drawn (f ~ 0) is in the register, with its live state, colour and intensity. Only the lights that
      // TINGE are of interest (they are the ones with a glow around the ball); with the switch off this is one test.
      const bool diagQuesta = s_diag && sp.tinge;
      if (diagQuesta)
      {
         DiagLuce d;
         d.nome = sp.part ? sp.part->GetName() : string("?");
         d.stato = light->m_inPlayState;
         d.colore = (int)light->m_d.m_color;
         d.intensita = light->m_currentIntensity;
         d.full = full;
         d.f = f;
         d.coloreFoto = fr.colore;
         d.haBagliore = fr.haBagliore;
         d.bagW = (int)fr.bagW;
         d.bagH = (int)fr.bagH;
         s_diagLuci.push_back(std::move(d));
      }
      if (f < 0.004f)
      {
         if (sp.tinge && std::getenv("PLAY2D_PROVA_ALONE") != nullptr)
         {
            static int s_diag0 = 0;
            if (s_diag0 < 20)
            {
               s_diag0++;
               PLOGI << "Play2D R20D3 diag: '" << (sp.part ? sp.part->GetName() : string("?")) << "' saltata per intensita: f " << f
                     << " full " << full << " intensita viva " << light->m_currentIntensity;
            }
         }
         continue;
      }
      if (sp.kind == "luce")
         s_litCount++;
      // R20D (07/12/2026, director after the owner's photo on the phone): a light that tinges is drawn as its GLOW DISC ONLY,
      // additive and centred on the LIVE light, scaled by the live intensity. The two passes of R20D3 (the mask written in the
      // alpha of the target, then the table) came out as SQUARES with hard borders on the phone and halved the frame rate:
      // they are GONE, and with them the 128x128 mask.
      if (sp.tinge)
      {
         if (fr.haBagliore && fr.bagW > 0.f && fr.bagH > 0.f && fr.bagPagina >= 0 && fr.bagPagina < (int)s_atlas.size())
         {
            // R20D (07/12/2026, TEST only): in the proof the glow must sit around the PHOTO ball, while the table script keeps
            // writing the light position (there is no game ball in a photo). Nothing of this runs without PLAY2D_PROVA_ALONE.
            double lbx = light->m_d.m_vCenter.x, lby = light->m_d.m_vCenter.y, lbz = light->m_d.m_bulbHaloHeight;
            Ball* const pallaProva = s_pallaProva != nullptr ? s_pallaProva : (g_pplayer->m_vball.empty() ? nullptr : g_pplayer->m_vball[0]);
            if (provaAlone && pallaProva)
            {
               const Vertex3Ds& bp = pallaProva->GetPosition();
               lbx = bp.x;
               lby = bp.y + 15.0;
               lbz = bp.z + 25.0;
            }
            double bxc, byc;
            if (ProiettaBakePixel((float)lbx, (float)lby, (float)lbz, bxc, byc))
            {
               const double hw = fr.bagW * 0.5, hh2 = fr.bagH * 0.5;
               Vertex3D_NoTex2 vb[4] = {
                  { (float)((bxc + hw) / s_bakedW * 2.0 - 1.0), (float)(1.0 - (byc - hh2) / s_bakedH * 2.0), 0.f, 0.f, 0.f, 1.f, fr.bagU1, fr.bagV0 },
                  { (float)((bxc - hw) / s_bakedW * 2.0 - 1.0), (float)(1.0 - (byc - hh2) / s_bakedH * 2.0), 0.f, 0.f, 0.f, 1.f, fr.bagU0, fr.bagV0 },
                  { (float)((bxc + hw) / s_bakedW * 2.0 - 1.0), (float)(1.0 - (byc + hh2) / s_bakedH * 2.0), 0.f, 0.f, 0.f, 1.f, fr.bagU1, fr.bagV1 },
                  { (float)((bxc - hw) / s_bakedW * 2.0 - 1.0), (float)(1.0 - (byc + hh2) / s_bakedH * 2.0), 0.f, 0.f, 0.f, 1.f, fr.bagU0, fr.bagV1 } };
               if (fr.bagPremoltiplicato)
               {
                  // R21B: add light ONLY where the table is (the target alpha is the shape of the table, see fondo.png).
                  // The colour of the vertex carries f in its rgb and in its alpha (shader fs_dmd: rgb * .rgb * .a).
                  rd->SetRenderState(RenderState::SRCBLEND, RenderState::DST_ALPHA);
                  rd->SetRenderState(RenderState::DESTBLEND, RenderState::ONE);
                  DisegnaQuadUV(rd, s_atlas[fr.bagPagina].sampler, vb, vec4(1.f, 1.f, 1.f, f));
                  rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
               }
               else
                  DisegnaQuadUV(rd, s_atlas[fr.bagPagina].sampler, vb, vec4(1.f, 1.f, 1.f, f));
               if (diagQuesta && !s_diagLuci.empty()) // R21B: what the register must say: drawn here, at this pixel
               {
                  s_diagLuci.back().disegnata = true;
                  s_diagLuci.back().px = bxc;
                  s_diagLuci.back().py = byc;
               }
            }
         }
         continue;
      }
      // R20D: a moving light is translated from the point where it was baked (rif) to its live position, with the very
      // projection of the ball (the camera of the bake), so the halo follows the ball as VPX does.
      float dxp = 0.f, dyp = 0.f;
      if (sp.mobile && s_haveVP)
      {
         double lx, ly, rx, ry;
         if (ProiettaBakePixel(light->m_d.m_vCenter.x, light->m_d.m_vCenter.y, light->m_d.m_bulbHaloHeight, lx, ly)
             && ProiettaBakePixel(sp.rifX, sp.rifY, sp.rifZ, rx, ry))
         {
            dxp = (float)(lx - rx);
            dyp = (float)(ly - ry);
         }
      }
      const float x0 = (fr.x + dxp) / s_bakedW * 2.f - 1.f, x1 = (fr.x + dxp + fr.w) / s_bakedW * 2.f - 1.f;
      const float yTop = 1.f - (fr.y + dyp) / s_bakedH * 2.f, yBot = 1.f - (fr.y + dyp + fr.h) / s_bakedH * 2.f;
      Vertex3D_NoTex2 v[4] = {
         { x1, yTop, 0.f, 0.f, 0.f, 1.f, fr.u1, fr.v0 },
         { x0, yTop, 0.f, 0.f, 0.f, 1.f, fr.u0, fr.v0 },
         { x1, yBot, 0.f, 0.f, 0.f, 1.f, fr.u1, fr.v1 },
         { x0, yBot, 0.f, 0.f, 0.f, 1.f, fr.u0, fr.v1 } };
      FitVerts(v, 4);
      const vec4 c(1.f, 1.f, 1.f, f);
      sh->SetTechnique(ShaderTechnique::basic_noDMD);
      if (!Page(fr).sampler)
         continue;
      sh->SetTexture(ShaderUniform::tex_sprite, Page(fr).sampler, SamplerFilter::SF_BILINEAR, SamplerAddressMode::SA_CLAMP, SamplerAddressMode::SA_CLAMP);
      sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
      sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
      sh->SetVector(ShaderUniform::vColor_Intensity, &c);
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_TRUE);
      rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
      rd->SetRenderState(RenderState::DESTBLEND, RenderState::ONE);
      MisuraQuad(sp.kind == "luce" ? MT_LUCE : MT_LUCE_ALONE, v);
      rd->DrawTexturedQuad(sh, v, true, NextDepth());
   }
   rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
   if (s_diag) // R21B: proof register, one line per second and one at once when a light that tinges changes
      Play2DDiag();
   if ((s_logFrame++ % 300) == 0)
      PLOGI << "Play2D: lights lit this frame " << s_litCount;
}

static void DrawLights(RenderDevice* rd) { DrawLightsPass(rd); }

// Height (VPX units) of the static table seen in a baked pixel (distance map + baking camera), -1e9 where it is empty
static float TableHeightAt(int X, int Y)
{
   const int W = (int)s_bakedW, H = (int)s_bakedH;
   if (s_dist.empty() || X < 0 || Y < 0 || X >= W || Y >= H)
      return -1e9f;
   const float d = s_dist[(size_t)Y * W + X];
   if (d > 1e8f)
      return -1e9f;
   const double nx = ((double)X + 0.5) / (double)W * 2.0 - 1.0, ny = 1.0 - ((double)Y + 0.5) / (double)H * 2.0;
   const double* const m = s_invVP; // double precision: see the note on s_cam / s_invVP (R16U)
   double a[4], b[4];
   for (int k = 0; k < 4; k++)
   {
      a[k] = nx * m[k] + ny * m[4 + k] + s_zNear * m[8 + k] + m[12 + k];
      b[k] = nx * m[k] + ny * m[4 + k] + (s_zNear + 0.5) * m[8 + k] + m[12 + k];
   }
   double dir[3];
   for (int k = 0; k < 3; k++)
      dir[k] = b[k] / b[3] - a[k] / a[3];
   const double l = sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
   return l > 0.0 ? (float)(s_cam[2] + dir[2] / l * (double)d) : -1e9f;
}

// Flashers drawn live as projected textured quads (no lighting): current image, color, opacity and blend mode.
// 2026-12-06 (owner's phone test: black ball, dark spot on a raised disc): VPX hides a flasher where the table or a ball
// is in front of it. Two passes: flashers lower than the balls are drawn BEFORE them (ball shadows the script moves under
// each ball, decals on the playfield), the others after; a flasher whose centre is under a static part of the table (a
// shadow under a raised disc, a decal under a ramp) is not drawn.
// Opacità con cui il flasher viene disegnato adesso (0 = non disegnato: nascosto, spento o senza colore). Una sola formula,
// usata sia dal disegno sia dal registro di stato delle foto (PLAY2D_STATO_LUCI), così le due non possono divergere.
static float FlasherOpacity(const Flasher* const fl)
{
   const FlasherData& d = fl->m_d;
   if (!d.m_isVisible || (fl->m_lockedByLS && !fl->m_inPlayState) || d.m_renderMode != FlasherData::RenderMode::FLASHER || d.m_color == 0)
      return 0.f;
   float alpha = (float)d.m_alpha;
   if (!d.m_szLightmap.empty())
      if (const Light* const lm = g_pplayer->m_ptable->GetLight(d.m_szLightmap))
         alpha *= (lm->m_d.m_intensity != 0.f && lm->m_d.m_intensity_scale != 0.f) ? lm->m_currentIntensity / (lm->m_d.m_intensity * lm->m_d.m_intensity_scale) : 0.f;
   return std::min(alpha * d.m_intensity_scale / 100.f, 1.f);
}

// R21N (08/12/2026): the alpha VPX really gives a flasher: its 'alpha' property times the intensity scale, over 100,
// NOT clamped to 1 (Flasher::Render: color = convertColor(m_color, alpha * m_intensity_scale / 100.0f); a table
// declaring alpha 500 asks for a light five times its colour, and that is what makes AB_ADD amplify the table). The
// clamped value above only says «how opaque is this flasher now» (0 = not drawn), which is what the photos' register
// reports, so the two functions stay separate.
static float FlasherAlphaFull(const Flasher* const fl)
{
   const FlasherData& d = fl->m_d;
   float alpha = (float)d.m_alpha;
   if (!d.m_szLightmap.empty())
      if (const Light* const lm = g_pplayer->m_ptable->GetLight(d.m_szLightmap))
         alpha *= (lm->m_d.m_intensity != 0.f && lm->m_d.m_intensity_scale != 0.f) ? lm->m_currentIntensity / (lm->m_d.m_intensity * lm->m_d.m_intensity_scale) : 0.f;
   return alpha * d.m_intensity_scale / 100.f;
}

// Baked flashers (R16J, 2026-12-06): the nucleus and the halo of a flasher, both in s_parts.
// Opacity of the flasher at FULL intensity of its lightmap: the image was baked in that state, so the current image is
// scaled by currentOpacity / this. Same formula as FlasherOpacity, with the lightmap light at full (ratio 1).
static float FlasherFullOpacity(const Flasher* const fl)
{
   const FlasherData& d = fl->m_d;
   if (!d.m_isVisible || d.m_renderMode != FlasherData::RenderMode::FLASHER || d.m_color == 0)
      return 0.f;
   return std::min((float)d.m_alpha * d.m_intensity_scale / 100.f, 1.f);
}

// One image of a baked sprite: quad in clip space from its rectangle in baked pixels, alpha and blend mode given by the caller
static void DrawBakedSprite(RenderDevice* rd, const Frame& fr, float alpha, const RenderState::RenderStateValue dst, const int misura = MT_FLASHER)
{
   Shader* const sh = rd->m_DMDShader;
   if (!Page(fr).sampler || alpha <= 0.f)
      return;
   const float x0 = fr.x / s_bakedW * 2.f - 1.f, x1 = (fr.x + fr.w) / s_bakedW * 2.f - 1.f;
   const float yTop = 1.f - fr.y / s_bakedH * 2.f, yBot = 1.f - (fr.y + fr.h) / s_bakedH * 2.f;
   Vertex3D_NoTex2 v[4] = {
      { x1, yTop, 0.f, 0.f, 0.f, 1.f, fr.u1, fr.v0 },
      { x0, yTop, 0.f, 0.f, 0.f, 1.f, fr.u0, fr.v0 },
      { x1, yBot, 0.f, 0.f, 0.f, 1.f, fr.u1, fr.v1 },
      { x0, yBot, 0.f, 0.f, 0.f, 1.f, fr.u0, fr.v1 } };
   FitVerts(v, 4);
   const vec4 c(1.f, 1.f, 1.f, alpha);
   sh->SetTechnique(ShaderTechnique::basic_noDMD);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   sh->SetTexture(ShaderUniform::tex_sprite, Page(fr).sampler, SamplerFilter::SF_BILINEAR, SamplerAddressMode::SA_CLAMP, SamplerAddressMode::SA_CLAMP);
   sh->SetVector(ShaderUniform::vColor_Intensity, &c);
   rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_TRUE);
   rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
   rd->SetRenderState(RenderState::DESTBLEND, dst);
   MisuraQuad(misura, v);
   rd->DrawTexturedQuad(sh, v, true, NextDepth());
}

static void DrawFlashers(RenderDevice* rd, const ModelViewProj& mvp, bool overBalls)
{
   if (!overBalls)
      s_flaCottiN = s_flaViviN = s_flaScriptN = 0;
   float topBall = -1e9f;
   for (Ball* ball : g_pplayer->m_vball)
      if (ball->m_d.m_visible)
         topBall = std::max(topBall, ball->GetPosition().z);
   Shader* const sh = rd->m_DMDShader;
   sh->SetTechnique(ShaderTechnique::basic_noDMD);
   sh->SetVector(ShaderUniform::glassArea, 0.f, 0.f, 1.f, 1.f);
   sh->SetVector(ShaderUniform::glassPad, 0.f, 0.f, 0.f, 0.f);
   for (Flasher* fl : s_flashers)
   {
      const FlasherData& d = fl->m_d;
      if (!d.m_isVisible || (fl->m_lockedByLS && !fl->m_inPlayState) || d.m_renderMode != FlasherData::RenderMode::FLASHER || d.m_color == 0)
         continue;
      if ((d.m_height < topBall) == overBalls)
         continue;
      if (s_scriptCotti.count(fl->GetName()))
      {
         // R16T, 2026-12-06: the table script shows / hides this flasher, so it was baked as a part of the script ('script*')
         // and the game draws it in the live state the script gives it. Drawing it here too (baked flasher or live quad) put
         // a second copy on the screen: the double image of R16J (recordplate 27-29 levels over 10-12).
         s_flaScriptN++;
         continue;
      }
      const float opacity = FlasherOpacity(fl);
      if (opacity <= 0.f)
         continue;
      if (const auto it = s_flaCotti.find(fl->GetName()); it != s_flaCotti.end())
      {
         // BAKED flasher: the image VPX itself drew in the bake, scaled by the current opacity. Its own coverage by the
         // table is already inside the image (the bake had the depth test), so the centre test below is not used here
         const float full = FlasherFullOpacity(fl);
         const float f = full > 0.f ? std::min(opacity / full, 1.f) : 0.f;
         if (f <= 0.f)
            continue;
         s_flaCottiN++;
         if (it->second.first >= 0 && !s_parts[it->second.first].frames.empty())
            DrawBakedSprite(rd, s_parts[it->second.first].frames[0], f, RenderState::INVSRC_ALPHA); // 'over': at f = 1 exactly the baked pixel
         if (it->second.second >= 0 && !s_parts[it->second.second].frames.empty())
            DrawBakedSprite(rd, s_parts[it->second.second].frames[0], f, RenderState::ONE, MT_FLASHER_ALONE); // bloom halo, additive as the lights
         continue;
      }
      s_flaViviN++;
      Texture* const img = g_pplayer->m_ptable->GetImage(d.m_szImageA);
      if (!img)
         continue;
      Vertex3D_NoTex2 q[4];
      if (!fl->GetPlay2DQuad(q))
         continue;
      for (auto& v : q)
      {
         if (s_haveVP)
         {
            // Baking camera, as the balls: always aligned with the baked images
            double c[4];
            for (int k = 0; k < 4; k++)
               c[k] = v.x * s_vp[k] + v.y * s_vp[4 + k] + v.z * s_vp[8 + k] + s_vp[12 + k];
            v.x = (float)(c[0] / c[3]);
            v.y = (float)(c[1] / c[3]);
         }
         else
         {
            Vertex3Ds p(v.x, v.y, v.z);
            mvp.GetModelViewProj(0).MultiplyVector(p);
            v.x = p.x;
            v.y = p.y;
         }
         v.z = 0.f;
      }
      {
         // under a static part of the table: hidden, as in VPX (centre of the quad, baked pixels)
         const float cx = (q[0].x + q[1].x + q[2].x + q[3].x) * 0.25f, cy = (q[0].y + q[1].y + q[2].y + q[3].y) * 0.25f;
         if (s_haveVP && TableHeightAt((int)((cx + 1.f) * 0.5f * s_bakedW), (int)((1.f - cy) * 0.5f * s_bakedH)) > d.m_height + 10.f)
            continue;
      }
      FitVerts(q, 4);
      // Outline order p0 p1 p2 p3 -> triangle strip p0 p1 p3 p2
      const Vertex3D_NoTex2 strip[4] = { q[0], q[1], q[3], q[2] };
      // R21N (08/12/2026): the LIVE flasher is drawn with the very formula of VPX, not with a plain additive quad. VPX
      // (src/parts/flasher.cpp:1104-1120 with fs_flasher.sc) does NOT add the light: for AB_ADD its blend is
      // REVSUBTRACT/SRC_ALPHA/INVSRC_COLOR with src = -m*L and alpha = 1/m-1, which is
      //    dst' = dst * (1 + m * L) + (1 - m) * L
      // m = clamp(modulate_vs_add, 0.0001, 0.9999) and L = texel * colour * (alpha * intensity_scale / 100) * texel.a,
      // with alpha NOT clamped to 1 (a table declaring alpha 500 has 5). On the black of the playfield the old plain
      // ADD (dst + L) made the soft glow of a flasher a flat saturated quad a hard two-colour edge (R21N: the yellow
      // parallelogram of the slingshot of AoT), because with m ~ 1 VPX adds almost nothing there and only amplifies
      // what is already lit. The two terms are two additive passes with the fixed blend:
      //    (i)  SRCBLEND = DEST_COLOR, DESTBLEND = ONE, source = m*L        -> dst + dst * m * L
      //    (ii) SRCBLEND = SRC_ALPHA,  DESTBLEND = ONE, source = (1 - m)*L  -> dst + (1 - m) * L
      // (the rgb the sprite shader emits is texel * colour * colour.a, its alpha is the texel alpha, see fs_dmd.sc).
      // AB_ABSORB (a negative 'modulate vs add') is dst' = L + dst * (1 - m * coverage): SRCBLEND = ONE with
      // DESTBLEND = INVSRC_ALPHA.
      const float alphaPiena = FlasherAlphaFull(fl); // alpha * intensity_scale / 100, not clamped (log: the old value)
      const vec3 colore((float)(d.m_color & 0xFF) / 255.f, (float)((d.m_color >> 8) & 0xFF) / 255.f, (float)((d.m_color >> 16) & 0xFF) / 255.f);
      const float modula = std::min(std::max(d.m_modulate_vs_add, 0.0001f), 0.9999f);
      // R16Z_2d (2026-12-06): a flasher placed under a see-through plastic is drawn with the VEILED copy of its image (made once, at
      // load, or here the first time if the script gives it another image). Only the low pass is veiled: the pass after the balls
      // holds what stands in front of them. No copy (no plastic over it, unreadable image, budget): the original image, as before.
      // R16Z_2e (2026-12-06): the copy holds only the rectangle of texels the veil changes, so the quad is CUT in pieces around it:
      // the pieces use the original image and meet the copy exactly on the same edges (the uv of a flasher is a simple rectangle, so
      // positions and uvs interpolate linearly), the copy has 2 texels of untouched margin for its bilinear filter: no seam, no line.
      // R16Z_2d/R16Z_2h (2026-12-06): a flasher placed under a see-through plastic is drawn with the VEILED copy of its image (made once,
      // at load, or here the first time if the script gives it another image). Only the low pass is veiled: the pass after the balls holds
      // what stands in front of them. No copy (no plastic over it, unreadable image, budget): the original image, as before.
      // Memory (R16Z_2h): the original image is only asked to the texture manager when it is really drawn, so for a veiled flasher the
      // GPU holds the copy in its place and not both. A sampler already loaded for another flasher of the same image is reused by the
      // texture manager, so the MB of that image count once (see the log of the memory, PLAY2D_VELO_MEMORIA).
      const VeloImg* velo = nullptr;
      if (!overBalls)
      {
         const string key = fl->GetName() + '|' + img->GetName();
         const auto itv = s_veloImgs.find(key);
         if (itv != s_veloImgs.end())
            velo = &itv->second;
         else if (VeloFlasherImage(rd, fl, img, d.m_addBlend != FlasherData::AB_NONE, "at draw"))
            velo = &s_veloImgs[key]; // the script gave the flasher another image: veiled the first time it is drawn
      }
      rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
      rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
      sh->SetTexture(ShaderUniform::tex_sprite, velo ? velo->sampler : rd->m_texMan.LoadTexture(img, true), SamplerFilter::SF_BILINEAR,
         SamplerAddressMode::SA_CLAMP, SamplerAddressMode::SA_CLAMP);
      MisuraQuad(MT_FLASHER, strip);
      const float profondita = NextDepth();
      auto passa = [&](const float scala, const RenderState::RenderStateValue srcBlend, const RenderState::RenderStateValue dstBlend)
      {
         // the rgb of the sprite shader is texel * colour * colour.a, so the source term L is colour*alpha on the rgb and
         // the texel alpha stays in the alpha channel (where SRC_ALPHA takes it)
         const vec4 c(colore.x * scala, colore.y * scala, colore.z * scala, alphaPiena);
         sh->SetVector(ShaderUniform::vColor_Intensity, &c);
         rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_TRUE);
         rd->SetRenderState(RenderState::SRCBLEND, srcBlend);
         rd->SetRenderState(RenderState::DESTBLEND, dstBlend);
         rd->DrawTexturedQuad(sh, strip, true, profondita);
      };
      if (d.m_addBlend == FlasherData::AB_ABSORB)
         passa(1.f, RenderState::ONE, RenderState::INVSRC_ALPHA); // dst' = L + dst * (1 - coverage)
      else if (d.m_addBlend != FlasherData::AB_NONE)
      {
         passa(modula, RenderState::DST_COLOR, RenderState::ONE);          // dst' = dst + dst * m * L
         passa(1.f - modula, RenderState::SRC_ALPHA, RenderState::ONE);    // dst' = dst + (1 - m) * L
      }
      else
         passa(1.f, RenderState::SRC_ALPHA, RenderState::INVSRC_ALPHA);    // plain alpha blend, as VPX (enableAlphaBlend)
      rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
      rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
   }
   rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
   rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
   if (overBalls && (s_logFrame % 300) == 0)
      PLOGI << "Play2D: flashers drawn this frame: " << s_flaCottiN << " baked, " << s_flaViviN << " live, " << s_flaScriptN
            << " skipped (drawn by a baked part of the script)";
}

// Test only (PLAY2D_STATO_LUCI=file): state of every light and flasher at the moment a photo is taken, one line each, so
// two photos (3D live rendering vs Play2D) can be compared only where the two are in the same state.
//   foto <photo> luce <name> <current intensity> <full intensity (= m_intensity * m_intensity_scale)>
//   foto <photo> flasher <name> <intensity scale> <opacity drawn now> x0 y0 z0 x1 y1 z1 x2 y2 z2 x3 y3 z3
// (the four corners are the quad in table units, the same one DrawFlashers projects, so the measuring script can find the zone)
static void LogStateOfLights(const string& photo)
{
   const char* const path = std::getenv("PLAY2D_STATO_LUCI");
   if (!path || !*path || !g_pplayer || !g_pplayer->m_ptable)
      return;
   static std::ofstream s_state(path, std::ios::trunc);
   if (!s_state)
      return;
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
   {
      if (part->GetItemType() == eItemLight)
      {
         const Light* const l = static_cast<const Light*>(part);
         s_state << "foto " << photo << " luce " << part->GetName() << ' ' << l->m_currentIntensity << ' '
                 << (l->m_d.m_intensity * l->m_d.m_intensity_scale) << '\n';
      }
      else if (part->GetItemType() == eItemFlasher)
      {
         const Flasher* const fl = static_cast<const Flasher*>(part);
         s_state << "foto " << photo << " flasher " << part->GetName() << ' ' << fl->m_d.m_intensity_scale << ' '
                 << FlasherOpacity(fl);
         Vertex3D_NoTex2 q[4];
         if (fl->GetPlay2DQuad(q))
            for (int k = 0; k < 4; k++)
               s_state << ' ' << q[k].x << ' ' << q[k].y << ' ' << q[k].z;
         else
            for (int k = 0; k < 12; k++)
               s_state << " 0";
         s_state << '\n';
      }
   }
   s_state.flush();
}

// R16X_2b (2026-12-06), test only, off unless PLAY2D_COLPO_BUMPER=<ms> is set: every <ms> milliseconds the hit event of every
// bumper is raised, which is exactly what a ball striking it does (Bumper::UpdateAnimation then runs the ring animation, and
// Play2D draws the hit from that state). Nothing of the physics, of the script or of the table is changed by it.
// Photos: PLAY2D_CATTURE=<folder> with PLAY2D_CATTURE_OGNI=<ms> takes a screenshot every <ms> milliseconds, named
// colpo_<ms since the first hit>.png, and writes one log line with the frame, the ring offset, the limit and t of every
// bumper, so every phase of the animation (at rest, going down, fully down, coming back up, at rest again) is found in the
// photos by its numbers.
static void TestBumperHit()
{
   const char* const env = std::getenv("PLAY2D_COLPO_BUMPER");
   if (!env || !*env)
      return;
   const int everyHit = std::max(1, atoi(env));
   const char* const dir = std::getenv("PLAY2D_CATTURE");
   static vector<Bumper*> s_bumpers;
   static std::chrono::steady_clock::time_point s_start;
   static int s_everyShot = 0, s_hits = 0;
   static long long s_lastHit = -1, s_lastShot = -1;
   static bool s_started = false;
   if (!s_started)
   {
      s_started = true;
      // The parts are animated only while the player is playing, and a player without the window focus pauses: same trick as
      // the other test tools of this file
      Player::s_ignoreWndFocus = true;
      if (const char* const o = std::getenv("PLAY2D_CATTURE_OGNI"))
         s_everyShot = std::max(1, atoi(o));
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetItemType() == eItemBumper)
            if (static_cast<Bumper*>(part)->GetHitCircle())
               s_bumpers.push_back(static_cast<Bumper*>(part));
      s_start = std::chrono::steady_clock::now();
      PLOGI << "Play2D colpo bumper: " << s_bumpers.size() << " bumpers hit every " << everyHit << " ms, "
            << (s_everyShot > 0 && dir && *dir ? "a photo every " + std::to_string(s_everyShot) + " ms in " + dir : "no photos"s);
   }
   const long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - s_start).count();
   if (ms / everyHit != s_lastHit)
   {
      s_lastHit = ms / everyHit;
      s_hits++;
      for (Bumper* const b : s_bumpers)
      {
         // R18D (07/12/2026), test only: PLAY2D_COLPO_BUMPER_DIR="dx,dy" (VPU, from the centre of the bumper) makes the
         // forced hit come from that side, i.e. exactly the position a ball arriving from there would give in VPX
         // (collideex.cpp stores the ball position in the hit circle). Bumper::UpdateSkirt then leans the skirt that way.
         static const char* const dirEnv = std::getenv("PLAY2D_COLPO_BUMPER_DIR");
         static bool dirLetto = false;
         static float dirX = 0.f, dirY = 0.f;
         if (!dirLetto)
         {
            dirLetto = true;
            if (dirEnv && *dirEnv)
               if (sscanf(dirEnv, "%f,%f", &dirX, &dirY) == 2)
                  PLOGI << "Play2D colpo bumper: colpo da (" << dirX << ", " << dirY << ") VPU dal centro";
         }
         if (dirEnv && *dirEnv)
            b->GetHitCircle()->m_bumperanim_hitBallPosition = Vertex3Ds(b->m_d.m_vCenter.x + dirX, b->m_d.m_vCenter.y + dirY, 0.f);
         b->GetHitCircle()->m_bumperanim_hitEvent = true;
      }
   }
   if (s_everyShot <= 0 || !dir || !*dir || ms / s_everyShot == s_lastShot)
      return;
   s_lastShot = ms / s_everyShot;
   const string name = "colpo_" + std::to_string(ms) + ".png";
   // The numbers of the frame that is being drawn right now (the drawing reads these very values): one line per bumper
   std::ostringstream o;
   o << "Play2D colpo bumper: ms " << ms << " colpo " << s_hits << " foto " << name;
   for (Bumper* const b : s_bumpers)
   {
      const BumperHitCircle* const hc = b->GetHitCircle();
      const float limit = b->m_d.m_ringDropOffset + b->m_d.m_heightScale * 0.5f;
      const float t = limit > 0.f ? std::clamp(-hc->m_bumperanim_ringAnimOffset / limit, 0.f, 1.f) : 0.f;
      o << " | " << b->GetName() << ' ' << hc->m_bumperanim_ringAnimOffset << " t " << t << " gonna (" << b->GetSkirtRotXForExport2D() << ", "
        << b->GetSkirtRotYForExport2D() << ")";
   }
   PLOGI << o.str();
   g_pplayer->m_renderer->m_renderDevice->CaptureScreenshot({ g_pplayer->m_playfieldWnd }, { std::filesystem::path(dir) / name }, [](bool) { }, 1);
}

// R17A (07/12/2026): photos of the ball on a list of points, for the check of the ball under the see-through parts
// (strumenti/controlla_pallina_2d.py). The very same four photos are taken in VPX (Export2D, VPX_EXPORT2D_PASSO=foto): ball
// and no ball, each with the see-through parts drawn and with them ignored (PLAY2D_TRASP_NASCOSTA=1, see DrawBallMasked).
// The contrast the table leaves to the ball is the ratio of the two differences, so the two worlds are compared point by
// point. Nothing here knows a table or a part name (D-029): the points come from the caller.
static void FotoPallina(const char* const spec)
{
   struct Punto
   {
      string nome;
      Vertex3Ds pos;
   };
   static std::vector<Punto> punti;
   static bool letto = false, fine = false;
   static size_t i = 0;
   static int fase = 0; // 0 C1, 1 C0, 2 O1, 3 O0 (R17B: one run, same table state)
   static int conta = 0, attesa = 4, frame = 0;
   static bool occupato = false;
   static std::atomic<bool> fatta { false };
   static Ball* palla = nullptr;
   static std::filesystem::path out;
   static const char* const varianti[4] = { "C1", "C0", "O1", "O0" };
   if (!letto)
   {
      letto = true;
      std::ifstream f(spec);
      nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
      if (!j.is_object())
      {
         PLOGE << "Play2D foto: list of points unreadable (" << spec << ")";
         fine = true;
         return;
      }
      attesa = std::max(1, j.value("attesa", 4));
      out = j.value("uscita", string());
      for (const nlohmann::json& p : j.value("punti", nlohmann::json::array()))
         punti.push_back({ p.value("nome", string()), Vertex3Ds(p.value("x", 0.f), p.value("y", 0.f), p.value("z", 0.f)) });
      Player::s_ignoreWndFocus = true; // the photos must not stop when the window loses the focus
      PLOGI << "Play2D foto: " << punti.size() << " points, variants C1 C0 O1 O0 in one run, "
            << attesa << " frames before each photo, folder " << out.string();
   }
   if (fine || !g_pplayer)
      return;
   if (fatta.exchange(false)) // the previous photo is on disk: next variant, or next point
   {
      occupato = false;
      conta = 0;
      if (++fase > 3)
         fase = 0, i++;
   }
   frame++;
   if (frame < 90) // the game settles (lights, first frames)
      return;
   if (i >= punti.size())
   {
      fine = true;
      PLOGI << "Play2D foto: done, " << punti.size() << " points";
      g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   const Punto& p = punti[i];
   if (palla == nullptr || std::find(g_pplayer->m_vball.begin(), g_pplayer->m_vball.end(), palla) == g_pplayer->m_vball.end())
      palla = g_pplayer->CreateBall(p.pos.x, p.pos.y, p.pos.z, 0.f, 0.f, 0.f, 25.f, 1.f);
   if (palla)
   {
      // R17G (07/12/2026): the ball is put back where it is EVERY frame, also while a photo is being written (occupato).
      // The physics runs after the drawing (Play2D::Render), so during the frames of waiting the free ball kept falling
      // and sliding (R17F: z 25.55 -> 25.02, y 1394.00 -> 1396.12): C1/C0 and O1/O0 were taken with the ball in a slightly
      // different place, and the O1 reference then measured a sliver of ball. Position and speed are therefore written
      // before the wait test, so all four photos of a point show the ball in exactly the same place.
      palla->SetPosition(p.pos);
      palla->SetVelocity(vec3(0.f, 0.f, 0.f));
      palla->m_d.m_visible = fase == 0 || fase == 2;
   }
   // R20D2 (07/12/2026, TEST only, off by default): PLAY2D_PROVA_ALONE=<colore> puts every light that TINGES (by rule: bulb
   // light with modulate_vs_add >= 0.5, never by name) at the given colour and at its baked intensity, and makes it follow the
   // ball as the table script does (x, y + 15, halo height z + 25). It is the state a photo needs to show the halo; the real
   // game is driven by the script, nothing of this runs without the variable.
   if (const char* const alone = std::getenv("PLAY2D_PROVA_ALONE"); alone && *alone)
   {
      static const int coloreAlone = std::atoi(alone);
      const char* const virgola = strchr(alone, ',');
      const float intensitaAlone = virgola ? (float)atof(virgola + 1) : 0.f; // R20D5: colour[,intensity]
      for (SpritePart& sp : s_parts)
         if (sp.kind == "luce" && sp.tinge && sp.part)
            if (Light* const l = static_cast<Light*>(sp.part))
            {
               l->m_d.m_color = l->m_d.m_color2 = (COLORREF)coloreAlone;
               l->m_d.m_intensity = intensitaAlone > 0.f ? intensitaAlone : 0.f; // R20D5: the intensity of the proof, if given
               if (l->m_d.m_intensity <= 0.f)
                  for (const Frame& fr2 : sp.frames)
                     if (fr2.intensitaCotta > 0.f)
                     {
                        l->m_d.m_intensity = fr2.intensitaCotta;
                        break;
                     }
               l->m_d.m_intensity_scale = 1.f;
               l->setInPlayState(1.f);
               s_pallaProva = palla; // R20D (TEST): the proof draws the glow around this very ball
               if (palla)
               {
                  l->m_d.m_vCenter.x = palla->GetPosition().x;
                  l->m_d.m_vCenter.y = palla->GetPosition().y + 15.f;
                  l->m_d.m_bulbHaloHeight = palla->GetPosition().z + 25.f;
               }
            }
   }
   s_fotoTraspNascosta = fase >= 2;
   // R17L (07/12/2026): the SAME light state as the world of the bake, i.e. every light out, exactly as Export2D::FotoFrame
   // holds the lights of the 3D photo. It is the state of fondo.png (a static prepass frame draws no light) and the only
   // one the two worlds can share at any instant: the 2D game adds the baked light sprites at the intensity the light show
   // has NOW, the 3D run at the intensity it has in ITS own frames, so any other state would put the moving lights into the
   // difference instead of the ball. Written every frame before the drawing (m_currentIntensity is what DrawLightsPass and
   // FlasherOpacity read), also while a photo is being written.
   // R17L: state of the lights, see the comment above. R17M (07/12/2026): TEST switch, off by default,
   // PLAY2D_FOTO_LUCI_PIENE=1 keeps the lights at full intensity instead of 0, so the flashers (which read their lightmap
   // light through FlasherOpacity) are drawn as well: it is the only way to see in a 2D photo the flashers that the game
   // draws AFTER the balls, the ones that can put light over a ball.
   static const bool s_fotoLuciPiene = std::getenv("PLAY2D_FOTO_LUCI_PIENE") != nullptr;
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemLight)
      {
         Light* const light = static_cast<Light*>(part);
         light->m_currentIntensity = s_fotoLuciPiene ? light->m_d.m_intensity * light->m_d.m_intensity_scale : 0.f;
         // R20D2 (TEST): with PLAY2D_PROVA_ALONE the lights that TINGE stay ON at their baked intensity while every other light
         // is in the state of fondo.png, so the photos show the halo of the test over the table they are drawn on.
         if (std::getenv("PLAY2D_PROVA_ALONE") != nullptr)
            for (const SpritePart& sp2 : s_parts)
               if (sp2.kind == "luce" && sp2.tinge && sp2.part == light)
               {
                  light->m_currentIntensity = light->m_d.m_intensity * light->m_d.m_intensity_scale;
                  break;
               }
      }
   // R17B (07/12/2026): only the photo ball may be drawn. The table can have its own
   // ball(s) during a normal game; their movement would make C1-C0 contain more than
   // the photo ball and break the measurement. They stay in the physics but invisible.
   // R17G: also during the frames in which a photo is being written (it is a state of
   // the balls, not an action of the run, so it is kept before the wait test).
   for (Ball* b : g_pplayer->m_vball)
      if (b != palla)
         b->m_d.m_visible = false;
   if (occupato) // one photo at a time: the ball has just been put back, nothing else to do this frame
      return;
   // R17B (07/12/2026): save where the ball is in the FULL playfield-window photo. The
   // playfield window can have black bands / a viewport area, so the checker cannot use
   // a simple scale of the bake frame. The primary view knows its output area, so the
   // exact pixel of the ball centre and its radius are written once per point.
   if (fase == 0 && s_haveVP)
   {
      auto projBall = [](const Vertex3Ds& pt, float r, float& cx, float& cy, float& rx)
      {
         auto proj = [](double x, double y, double z, double& ox, double& oy)
         {
            double q[4];
            for (int k = 0; k < 4; k++)
               q[k] = x * s_vp[k] + y * s_vp[4 + k] + z * s_vp[8 + k] + s_vp[12 + k];
            ox = q[0] / q[3];
            oy = q[1] / q[3];
         };
         double x, y, ex, ey;
         proj(pt.x, pt.y, pt.z, x, y);
         proj(pt.x + r, pt.y, pt.z, ex, ey);
         cx = (float)x;
         cy = (float)y;
         rx = fabsf((float)(ex - x));
      };
      RenderView* const view = g_pplayer->m_renderer->GetPrimaryView();
      const RenderTarget* const rt = view ? view->GetOutput() : nullptr;
      if (view && rt)
      {
         float cx, cy, rx;
         projBall(p.pos, 25.f, cx, cy, rx);
         const vec4 area = view->GetOutputAreaClip(); // left, bottom, right, top (clip space)
         const float nx = (cx - area.x) / std::max(1e-6f, area.z - area.x);
         const float ny = (area.w - cy) / std::max(1e-6f, area.w - area.y);
         const float rpx = rx / std::max(1e-6f, area.z - area.x) * (float)rt->GetWidth();
         nlohmann::json j = { { "nome", p.nome }, { "centro_px", { nx * (float)rt->GetWidth(), ny * (float)rt->GetHeight() } }, { "raggio_px", rpx } };
         std::ofstream f(out / (p.nome + "_pos.json"), std::ios::trunc);
         f << j.dump() << "\n";
      }
   }
   // (the other balls were hidden above, before the wait test: they stay hidden every frame)
   if (++conta < attesa)
      return;
   conta = 0;
   occupato = true;
   const string nome = p.nome + "_" + varianti[fase] + ".png";
   g_pplayer->m_renderer->m_renderDevice->CaptureScreenshot({ g_pplayer->m_playfieldWnd }, { out / nome },
      [](bool ok) { if (!ok) PLOGE << "Play2D foto: photo not written"; fatta = true; }, 3);
}

// R18E (07/12/2026): WHOLE TABLE photo of the 2D game, in the same states of light and without any ball, for the
// completeness check of the package (strumenti/controlla_tavolo_2d.py). It is the 2D half of Export2D's step «schermo»:
// the 3D photo of the whole table is taken in the camera and the size of the bake, this one is the playfield window of
// Play2D, and the tool puts the two on the same grid with the numbers written here (window size and the fit factors the
// renderer uses to keep the proportions of the baked images).
// TEST ONLY, off by default (PLAY2D_FOTO_TAVOLO=<file>), nothing of the normal game changes.
// The file is {"attesa": N, "uscita": "<folder>", "stati": [ ... ]}, one photo <uscita>/<nome>.png per state:
//   {"nome": "spente",  "luci": 0}   every light at 0 (the state of fondo.png, the same of the 3D photo);
//   {"nome": "accese",  "luci": 1}   every light at its own full level (m_intensity * m_intensity_scale), the very level
//                                    the 3D photo uses with VPX_EXPORT2D_SCHERMO «luci: 1»: not a maximum invented here;
//   {"nome": "gioco",   "stato": f}  the light state recorded from a game (file of PLAY2D_STATO_LUCI): the same instant
//                                    in both worlds;
//   {"nome": "libere",  "libere": 1} the lights as the running game has them (nothing forced): the state to RECORD.
//   {"nome": "x", "una": "<luce>"}   ONE light at its own full level, the others out: the same state of the 3D photo
//                                    (Export2D «una»), to tell a per-light baking error from a superposition error.
// The state of the lights is written every frame, like FotoPallina does, so no frame of the light show slips into a photo.
struct TavoloStato
{
   string nome;
   float luci = -1.f;    // fraction of the light's own full level (-1 = not used)
   bool libere = false;  // leave the lights to the running game
   string stato;         // recorded state to replay (empty = none)
   string una;           // name of the ONE light to hold at its full level (empty = none, R18F)
   // R18H (07/12/2026), TEST: numeric fields forced through the property the table script writes (empty = nothing forced)
   struct Forzatura { string parte, prop; float valore = 0.f; };
   std::vector<Forzatura> forzati;
};

// R18H (TEST): write a numeric property of a part through its script interface, as the table script does (only the photo
// tests use it: the game itself never writes anything here)
static void ScriviFloat(IEditable* part, const string& name, const float v)
{
   IDispatch* const d = part && part->GetIScriptable() ? part->GetIScriptable()->GetIDispatch() : nullptr;
   if (!d)
      return;
   const std::wstring w(name.begin(), name.end());
   LPOLESTR n = const_cast<LPOLESTR>(w.c_str());
   DISPID id;
   if (FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return;
   VARIANT a;
   VariantInit(&a);
   V_VT(&a) = VT_R4;
   V_R4(&a) = v;
   DISPID put = DISPATCH_PROPERTYPUT;
   DISPPARAMS prm = { &a, &put, 1, 1 };
   d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYPUT, &prm, nullptr, nullptr, nullptr);
}

static void FotoTavolo(const char* const spec)
{
   static std::vector<TavoloStato> stati;
   static std::map<string, float> registrate; // recorded intensity per light name
   static bool letto = false, fine = false;
   static size_t i = 0;
   static int conta = 0, attesa = 60, frame = 0;
   static bool occupato = false;
   static std::atomic<bool> fatta { false };
   static std::filesystem::path out;
   if (!letto)
   {
      letto = true;
      std::ifstream f(spec);
      nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
      if (!j.is_object())
      {
         PLOGE << "Play2D foto tavolo: list of states unreadable (" << spec << ")";
         fine = true;
         return;
      }
      attesa = std::max(1, j.value("attesa", 60));
      out = j.value("uscita", string());
      for (const nlohmann::json& js : j.value("stati", nlohmann::json::array()))
      {
         TavoloStato st;
         st.nome = js.value("nome", string());
         st.libere = js.value("libere", 0) != 0;
         st.luci = js.value("luci", -1.f);
         st.stato = js.value("stato", string());
         st.una = js.value("una", string());
         if (js.contains("forza") && js["forza"].is_array())
            for (const auto& jf : js["forza"])
            {
               TavoloStato::Forzatura fz;
               fz.parte = jf.value("parte", ""s);
               fz.prop = jf.value("prop", ""s);
               fz.valore = jf.value("valore", 0.f);
               if (!fz.parte.empty() && !fz.prop.empty())
                  st.forzati.push_back(fz);
            }
         if (st.nome.empty())
            continue;
         if (!st.stato.empty())
         {
            // Recorded state of a game: «foto <foto> luce <nome> <intensita> <pieno>» (see LogStateOfLights). A light that
            // is not in the file is off, which is what the game had when the state was recorded.
            std::ifstream sf(st.stato);
            string riga;
            int lette = 0;
            while (std::getline(sf, riga))
            {
               std::istringstream ss(riga);
               string a, b, c;
               float cur = 0.f, full = 0.f;
               if (!(ss >> a >> b >> c >> cur >> full))
                  continue;
               if (a != "foto" || b != "luce" || c.empty())
                  continue;
               registrate[c] = cur;
               lette++;
            }
            PLOGI << "Play2D foto tavolo: recorded light state " << st.stato << ", " << lette << " lights";
         }
         stati.push_back(st);
      }
      Player::s_ignoreWndFocus = true; // the photos must not stop when the window loses the focus
      PLOGI << "Play2D foto tavolo: " << stati.size() << " states, " << attesa << " frames each, folder " << out.string();
   }
   if (fine || !g_pplayer)
      return;
   if (fatta.exchange(false)) // the previous photo is on disk
   {
      occupato = false;
      conta = 0;
      i++;
   }
   frame++;
   if (frame < 90) // the game settles (lights, first frames), as in FotoPallina
      return;
   if (i >= stati.size())
   {
      fine = true;
      PLOGI << "Play2D foto tavolo: done, " << stati.size() << " states";
      g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   const TavoloStato& st = stati[i];
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemLight)
      {
         Light* const light = static_cast<Light*>(part);
         if (st.libere)
            continue; // the game's own state, nothing forced
         const float full = light->m_d.m_intensity * light->m_d.m_intensity_scale;
         if (!st.stato.empty())
         {
            const auto it = registrate.find(part->GetName());
            light->m_currentIntensity = it != registrate.end() ? it->second : 0.f;
         }
         else if (!st.una.empty()) // R18F: this light alone at its full level, the others out (same state as the 3D photo)
            light->m_currentIntensity = part->GetName() == st.una ? full : 0.f;
         else
            light->m_currentIntensity = st.luci * full;
      }
   for (Ball* b : g_pplayer->m_vball)
      b->m_d.m_visible = false; // no ball in any state: the table and its lights are what is compared
   // R18H (TEST): the numeric fields of the state, forced through the very property the table script writes, so that the
   // picture of the 2D game shows the pose of the very value the 3D photo has
   for (const TavoloStato::Forzatura& fz : st.forzati)
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetName() == fz.parte)
            ScriviFloat(part, fz.prop, fz.valore);
   LogStateOfLights(st.nome);
   if (occupato)
      return;
   if (++conta < attesa)
      return;
   conta = 0;
   occupato = true;
   // Where the baked frame lands in the window of the playfield: the game fits the baked images inside it keeping their
   // proportions (bars on the free sides, s_fitX/s_fitY in Render), so the tool needs these numbers to put the 3D photo
   // and this one on the same grid. Nothing here is guessed by the tool: they come from the renderer itself.
   if (RenderView* const view = g_pplayer->m_renderer->GetPrimaryView())
      if (const RenderTarget* const rt = view->GetOutput())
      {
         nlohmann::json j = { { "nome", st.nome }, { "larghezza", rt->GetWidth() }, { "altezza", rt->GetHeight() },
            { "fit_x", s_fitX }, { "fit_y", s_fitY }, { "cotto_larghezza", s_bakedW }, { "cotto_altezza", s_bakedH },
            { "luci", st.luci }, { "registrato", !st.stato.empty() }, { "libere", st.libere } };
         std::ofstream f(out / (st.nome + "_schermo.json"), std::ios::trunc);
         f << j.dump() << "\n";
      }
   g_pplayer->m_renderer->m_renderDevice->CaptureScreenshot({ g_pplayer->m_playfieldWnd }, { out / (st.nome + ".png") },
      [](bool ok) { if (!ok) PLOGE << "Play2D foto tavolo: photo not written"; fatta = true; }, 3);
}

// Test only (PLAY2D_PROVA_GRIGLIA, also in 3D to compare): balls held still on a grid of the playfield, to look at how
// they are covered. PLAY2D_PROVA_GRIGLIA=alto: dense grid on the upper part of the table
void TestGrid()
{
   static vector<std::pair<Ball*, Vertex3Ds>> s_test;
   static bool s_testDone = false;
   if (!g_pplayer)
      return;
   // R17A photo test: it drives the whole run, no other test mode is used at the same time
   if (const char* const foto = std::getenv("PLAY2D_FOTO_PALLINA"); foto && *foto)
   {
      FotoPallina(foto);
      return;
   }
   // R18E: whole table photo of the 2D game (TEST, off by default), the 2D half of Export2D's step «schermo»
   if (const char* const tav = std::getenv("PLAY2D_FOTO_TAVOLO"); tav && *tav)
   {
      FotoTavolo(tav);
      return;
   }
   TestBumperHit(); // R16X_2b (2026-12-06): forced bumper hits and photos, only with PLAY2D_COLPO_BUMPER
   // PLAY2D_LANCIO=speed: a ball shot up from the plunger at start; PLAY2D_REGISTRA=file: every ball position (x y z) of each frame
   if (const char* const rec = std::getenv("PLAY2D_REGISTRA"))
   {
      static std::ofstream s_rec(rec, std::ios::trunc);
      static int s_frame = 0;
      static bool s_launched = false;
      s_frame++;
      if (const char* const v = std::getenv("PLAY2D_LANCIO"); v && !s_launched && s_frame > 120)
      {
         s_launched = true;
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
            if (part->GetItemType() == eItemPlunger)
            {
               const Plunger* const pl = static_cast<Plunger*>(part);
               const float z = g_pplayer->m_ptable->GetSurfaceHeight(pl->m_d.m_szSurface, pl->m_d.m_v.x, pl->m_d.m_v.y) + 25.f;
               g_pplayer->CreateBall(pl->m_d.m_v.x, pl->m_d.m_v.y - pl->m_d.m_stroke - 30.f, z, 0.f, -(float)atof(v), 0.f, 25.f, 1.f);
               break;
            }
      }
      for (Ball* b : g_pplayer->m_vball)
         s_rec << s_frame << ' ' << (size_t)b << ' ' << b->GetPosition().x << ' ' << b->GetPosition().y << ' ' << b->GetPosition().z << '\n';
      s_rec.flush();
      // PLAY2D_CATTURE=folder too: a screenshot every 2 frames while the launched ball moves (60 of them)
      static int s_shots = 0;
      if (const char* const dir = std::getenv("PLAY2D_CATTURE"); dir && s_launched && s_frame % 2 == 0 && s_shots < 60)
      {
         char name[32];
         snprintf(name, sizeof(name), "m%03d_%04d.png", s_shots++, s_frame);
         g_pplayer->m_renderer->m_renderDevice->CaptureScreenshot({ g_pplayer->m_playfieldWnd }, { std::filesystem::path(dir) / name }, [](bool) { }, 1);
      }
   }
   // PLAY2D_RIPRODUCI=file (x y z per line) + PLAY2D_CATTURE=folder: one ball held at each position in turn, a screenshot
   // of each (same images in 3D and in 2D, to compare a recorded launch frame by frame); the app closes at the end
   // PLAY2D_FOTO_RIPETI=n: n photos of the same ball position (default 1 = as before)
   // PLAY2D_ATTESA=n (R16T, 2026-12-06): frames waited before each photo, whatever the position; off = as before (every frame,
   //   or one every 60 frames with PLAY2D_FOTO_RIPETI > 1). Needed with PLAY2D_TUTTE_ACCESE: the lights show up in the photo
   //   only after a few frames of the game logic
   // PLAY2D_STATO_LUCI=file: state of every light and flasher at each photo (see LogStateOfLights)
   if (const char* const rep = std::getenv("PLAY2D_RIPRODUCI"))
   {
      static vector<Vertex3Ds> s_pos;
      static Ball* s_ball = nullptr;
      static size_t s_k = 0;          // photo index: position * repeats + repeat
      static int s_frame = 0;
      static int s_lastShot = -1000;  // frame of the previous photo
      static int s_repeats = 1;
      static int s_attesa = 0;        // PLAY2D_ATTESA: frames per photo, 0 = as before
      static int s_recreate = 0;      // how many times the ball has been created again (it died: drained or removed)
      static bool s_envRead = false;
      static std::atomic<bool> s_busy { false };
      if (!s_envRead)
      {
         s_envRead = true;
         // Keep the game running even if the playfield window does not have the focus: Player::IsPlaying() requires the
         // focus, and a paused player does not animate the parts, so the lights would stay at 0 in the shots
         Player::s_ignoreWndFocus = true;
         if (const char* const r = std::getenv("PLAY2D_FOTO_RIPETI"))
            s_repeats = std::max(1, atoi(r));
         if (const char* const a = std::getenv("PLAY2D_ATTESA"))
            s_attesa = std::max(0, atoi(a));
      }
      if (s_pos.empty())
      {
         std::ifstream f(rep);
         float x, y, z;
         while (f >> x >> y >> z)
            s_pos.emplace_back(x, y, z);
      }
      s_frame++;
      if (s_frame < 180 || s_pos.empty())
         return;
      const size_t nPos = s_pos.size(), iPos = std::min(s_k / (size_t)s_repeats, nPos - 1);
      // The ball has to SURVIVE (R16T, 2026-12-06): where the table has nothing under it the real physics drops the ball and
      // the game destroys it (Player::DestroyBall), and the old pointer was then used on the next frame (crash / frozen
      // photo of a ball that is not in the table any more). A ball that is no longer in m_vball is created again.
      const auto alive = [](const Ball* b)
      {
         return b && std::find(g_pplayer->m_vball.begin(), g_pplayer->m_vball.end(), b) != g_pplayer->m_vball.end();
      };
      if (!alive(s_ball))
      {
         s_ball = g_pplayer->CreateBall(s_pos[iPos].x, s_pos[iPos].y, s_pos[iPos].z, 0.f, 0.f, 0.f, 25.f, 1.f);
         s_recreate++;
         PLOGI << "Play2D prova: ball created again at " << s_pos[iPos].x << ' ' << s_pos[iPos].y << ' ' << s_pos[iPos].z << " (created "
               << s_recreate << " times, " << g_pplayer->m_vball.size() << " balls in the table)";
      }
      s_ball->SetPosition(s_pos[iPos]);
      s_ball->SetVelocity(vec3(0.f, 0.f, 0.f));
      if (s_busy)
         return;
      if (s_k >= nPos * (size_t)s_repeats)
      {
         g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
         return;
      }
      const int attesa = s_attesa > 0 ? s_attesa : (s_repeats > 1 ? 60 : 1);
      if (s_frame - s_lastShot < attesa)
         return;
      s_lastShot = s_frame;
      char name[32];
      if (s_repeats > 1)
         snprintf(name, sizeof(name), "f%03d_r%d.png", (int)iPos, (int)(s_k % (size_t)s_repeats));
      else
         snprintf(name, sizeof(name), "f%03d.png", (int)s_k);
      // R16T, 2026-12-06: the TRUE position of the ball and how many balls are in the table at every photo, so a photo of a
      // ball that is not where it was put (physics moved it, or it fell and was destroyed) cannot be taken for a good one
      {
         const vec3& bp = s_ball->GetPosition();
         PLOGI << "Play2D prova: foto " << name << " palline " << g_pplayer->m_vball.size() << " pallina " << bp.x << ' ' << bp.y << ' ' << bp.z
               << " (chiesta " << s_pos[iPos].x << ' ' << s_pos[iPos].y << ' ' << s_pos[iPos].z << ')';
      }
      LogStateOfLights(name);
      s_busy = true;
      // PLAY2D_CATTURE missing: the run only logs the states (it used to crash on a null getenv) and goes on to the next
      // ball position, so a state comparison or a timing run does not need a folder of screenshots
      if (const char* const dir = std::getenv("PLAY2D_CATTURE"); dir && *dir)
         g_pplayer->m_renderer->m_renderDevice->CaptureScreenshot({ g_pplayer->m_playfieldWnd }, { std::filesystem::path(dir) / name },
            [](bool) { s_k++; s_busy = false; }, 4);
      else
      {
         s_k++;
         s_busy = false;
      }
      return;
   }
   // PLAY2D_COLPO=bumper name: a ball shot at that bumper at start; every frame the lights near it and the ring are logged
   if (const char* const target = std::getenv("PLAY2D_COLPO"))
   {
      static int s_f = 0;
      static Bumper* s_b = nullptr;
      if (++s_f == 120)
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
            if (part->GetItemType() == eItemBumper && part->GetName() == target)
            {
               s_b = static_cast<Bumper*>(part);
               const float z = g_pplayer->m_ptable->GetSurfaceHeight(s_b->m_d.m_szSurface, s_b->m_d.m_vCenter.x, s_b->m_d.m_vCenter.y) + 25.f;
               g_pplayer->CreateBall(s_b->m_d.m_vCenter.x + (float)atof(std::getenv("PLAY2D_COLPO_DX") ? std::getenv("PLAY2D_COLPO_DX") : "0"), s_b->m_d.m_vCenter.y + 110.f, z, 0.f, -(float)atof(std::getenv("PLAY2D_COLPO_V") ? std::getenv("PLAY2D_COLPO_V") : "20"), 0.f, 25.f, 1.f);
            }
      if (const char* const dir = std::getenv("PLAY2D_CATTURE"); dir && (s_f == 115 || s_f == 125))
         g_pplayer->m_renderer->m_renderDevice->CaptureScreenshot({ g_pplayer->m_playfieldWnd }, { std::filesystem::path(dir) / ("colpo_" + std::to_string(s_f) + ".png") }, [](bool) { }, 1);
      if (s_b && s_f < 300)
      {
         std::ostringstream o;
         o << "Play2D test frame " << s_f << " ring " << (s_b->GetHitCircle() ? s_b->GetHitCircle()->m_bumperanim_ringAnimOffset : 0.f);
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
            if (part->GetItemType() == eItemLight)
            {
               const Light* const l = static_cast<Light*>(part);
               const float dx = l->m_d.m_vCenter.x - s_b->m_d.m_vCenter.x, dy = l->m_d.m_vCenter.y - s_b->m_d.m_vCenter.y;
               if (dx * dx + dy * dy < 150.f * 150.f && l->m_currentIntensity > 0.001f)
                  o << ' ' << part->GetName() << '=' << l->m_currentIntensity;
            }
         PLOGI << o.str();
      }
   }
   const char* const mode = std::getenv("PLAY2D_PROVA_GRIGLIA");
   if (!mode)
      return;
   if (!s_testDone)
   {
      s_testDone = true;
      const PinTable* const t = g_pplayer->m_ptable;
      vector<float> ys, xs;
      if (string(mode).rfind("punti:", 0) == 0)
      {
         // Balls held at the positions listed in a file (x y z per line), e.g. taken from a recorded launch
         std::ifstream f(string(mode).substr(6));
         float x, y, z;
         while (f >> x >> y >> z)
            s_test.push_back({ g_pplayer->CreateBall(x, y, z, 0.f, 0.f, 0.f, 25.f, 1.f), Vertex3Ds(x, y, z) });
      }
      else if (string(mode) == "alto")
      {
         for (float f = 0.04f; f < 0.40f; f += 0.045f)
            ys.push_back(f);
         for (float f = 0.07f; f < 0.95f; f += 0.1f)
            xs.push_back(f);
      }
      else
      {
         ys = { 0.08f, 0.16f, 0.24f, 0.32f, 0.42f, 0.55f, 0.7f };
         xs = { 0.12f, 0.27f, 0.42f, 0.57f, 0.72f, 0.87f };
      }
      for (float fy : ys)
         for (float fx : xs)
         {
            const Vertex3Ds pos(t->m_left + (t->m_right - t->m_left) * fx, t->m_top + (t->m_bottom - t->m_top) * fy, 25.f);
            s_test.push_back({ g_pplayer->CreateBall(pos.x, pos.y, pos.z, 0.f, 0.f, 0.f, 25.f, 1.f), pos });
         }
   }
   for (auto& [b, pos] : s_test)
   {
      b->SetPosition(pos);
      b->SetVelocity(vec3(0.f, 0.f, 0.f));
   }
}

void Render(RenderView* view, bool runGameLogic)
{
   if (!s_avvisoFormato.empty() && g_pplayer->m_liveUI)
   {
      g_pplayer->m_liveUI->PushNotification(s_avvisoFormato, 15000);
      s_avvisoFormato.clear();
   }
   MisuraStart(); // measurement tool (PLAY2D_MISURA), does nothing when it is off
   const auto t_in = std::chrono::steady_clock::now();
   Renderer* const r = g_pplayer->m_renderer.get();
   RenderDevice* const rd = r->m_renderDevice;
   RenderTarget* const out = view->GetOutput();
   MisuraInizioFotogramma(out);
   double msLogic = 0.0;

   s_order = 1000000.f;
   // Keep the proportions of the baked images on any screen: fit them inside it (bars on the free sides)
   {
      const float outAspect = (float)out->GetWidth() / (float)std::max(1, out->GetHeight());
      const float bakedAspect = s_bakedW / std::max(1.f, s_bakedH);
      s_fitX = s_fitY = 1.f;
      if (s_bakedW > 1.f && fabsf(outAspect / bakedAspect - 1.f) > 0.005f)
      {
         if (outAspect > bakedAspect)
            s_fitX = bakedAspect / outAspect;
         else
            s_fitY = outAspect / bakedAspect;
      }
   }
   rd->SetRenderTarget("Play2D"s, out, false, true);
   rd->Clear(clearType::TARGET | clearType::ZBUFFER, 0x00000000);

   rd->SetRenderState(RenderState::ZENABLE, RenderState::RS_FALSE);
   rd->SetRenderState(RenderState::ZWRITEENABLE, RenderState::RS_FALSE);
   rd->SetRenderState(RenderState::CULLMODE, RenderState::CULL_NONE);
   rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_TRUE);
   rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
   rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
   rd->SetRenderState(RenderState::BLENDOP, RenderState::BLENDOP_ADD);

   // Static table (already lit and tonemapped on the PC)
   // Order (2026-12-06, owner's phone test: lit inserts were drawn OVER the raised flippers): static table, parts changed by
   // the script, moving parts but the flippers, lights (baked with every part at rest, so they also light bumper caps),
   // flashers lower than the balls (pictures on the playfield, ball shadows), flippers (they move over the inserts and the
   // pictures: in VPX a raised flipper hides what is under it), balls (R16X: each one drawn only where it is visible), parts
   // in front of a ball, other flashers
   // R16Z_2c (2026-12-06): this order is the one of VPX and it is NOT changed for the see-through plastics. The light images are
   // baked with the plastics in front of them, so they are already veiled; the low flashers are drawn live and are not, and in VPX
   // they stay OVER the lights (renderer/RenderPass.cpp: the lightmap inserts are opaque and drawn before the transparent parts,
   // which include the flashers), so a glass layer here would sum the additive lights over the flasher pictures and wash them out
   // (R16Z_2b, rejected). The veil of a live flasher is done on its own image, see s_veloImgs and DrawFlashers.
   // R21E: the background is COPIED (no blending): its colour is identical to the 3D everywhere, and the alpha of the
   // target keeps the shape of the table (fondo.png) for the bagliori. Nothing is drawn before it that uses the alpha.
   DrawQuad(rd, s_fondo, -1.f, -1.f, 1.f, 1.f, 0.f, 0.f, 1.f, 1.f, MT_FONDO, true);
   DrawRestLayer(rd);
   const ModelViewProj& mvp = view->GetMVP();
   // R22B (08/12/2026): the pieces the script moves and the pieces drawn by state are drawn TOGETHER, from the farthest
   // to the nearest, so the piece that stands higher on the table covers the one below it as in VPX
   DrawPezziOrdinati(rd, mvp);
   DrawLights(rd);
   rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
   rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
   DrawFlashers(rd, mvp, false); // before the flippers: names and pictures printed on the playfield stay under them
   DrawParts(rd, mvp, false, 2);

   // Balls on the playfield level go under the 'sopra' layer, balls on ramps over it
   if (!s_dist.empty())
   {
      // Exact cover: each ball drawn only where it is visible (R16X: the table in front of it is simply not drawn, so the
      // live drawing under the ball stays exactly as it is)
      size_t n = 0;
      s_coverFrame++;
      for (Ball* ball : g_pplayer->m_vball)
         if (ball->m_d.m_visible)
            DrawBallMasked(rd, mvp, ball, n++);
      DrawParts(rd, mvp, true); // raised flippers and parts in front of a ball cover it
      static int s_camLog = 0;
      if (s_haveVP && !g_pplayer->m_vball.empty() && (s_camLog++ % 600) == 0)
      {
         // How far the live camera puts the ball from the baking camera (pixels of the baked images)
         const vec3& bp = g_pplayer->m_vball[0]->GetPosition();
         Vertex3Ds live(bp.x, bp.y, bp.z);
         mvp.GetModelViewProj(0).MultiplyVector(live);
         float bx, by, brx;
         ProjectBall(mvp, bp, g_pplayer->m_vball[0]->GetRadius(), bx, by, brx);
         PLOGI << "Play2D: live camera vs baking camera, ball off by " << (live.x - bx) * 0.5f * s_bakedW << ", " << (live.y - by) * 0.5f * s_bakedH << " px";
      }
   }
   else
   {
      // Old baked folders: 'sopra' layer with a height threshold
      for (Ball* ball : g_pplayer->m_vball)
         if (ball->m_d.m_visible && ball->GetPosition().z < s_soglia)
            DrawBall(rd, mvp, ball);
      DrawQuad(rd, s_sopra, -1.f, -1.f, 1.f, 1.f, 0.f, 0.f, 1.f, 1.f, MT_SOPRA);
      for (Ball* ball : g_pplayer->m_vball)
         if (ball->m_d.m_visible && ball->GetPosition().z >= s_soglia)
            DrawBall(rd, mvp, ball);
   }

   DrawFlashers(rd, mvp, true);

   rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_FALSE);

   // Keep latency low: game logic after recording the table
   if (runGameLogic)
   {
      const auto t_logic = std::chrono::steady_clock::now();
      g_pplayer->UpdateGameLogic();
      msLogic = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_logic).count();
   }

   // Embedded backglass / score view in the top band, where the export put them (same place on any screen)
   if (!r->m_renderDevice->m_outputWnd.empty())
   {
      const VPX::Window* const wnd = r->m_renderDevice->m_outputWnd[0];
      const float cw = (float)wnd->GetWidth(), ch = (float)wnd->GetHeight();
      auto place = [&](VPX::RenderOutput& o, bool have, const float* rc)
      {
         if (!have || o.GetMode() != VPX::RenderOutput::OM_EMBEDDED || !o.GetEmbeddedWindow())
            return;
         const float left = (1.f - s_fitX) * 0.5f, top = (1.f - s_fitY) * 0.5f;
         o.GetEmbeddedWindow()->SetPos((int)lroundf((left + rc[0] * s_fitX) * cw), (int)lroundf((top + rc[1] * s_fitY) * ch));
         o.GetEmbeddedWindow()->SetSize((int)lroundf(rc[2] * s_fitX * cw), (int)lroundf(rc[3] * s_fitY * ch));
      };
      place(g_pplayer->m_backglassOutput, s_haveBackglassRect, s_backglassRect);
      place(g_pplayer->m_scoreViewOutput, s_haveScoreRect, s_scoreRect);
   }
   r->RenderEmbeddedAncillaryWindows(out);

   // FPS counter, top left of the band (setting ShowFPS)
   if (g_pplayer->m_ptable->GetSettings().GetPlayer_ShowFPS() != 0)
   {
      rd->SetRenderTarget("Play2D FPS"s, out, true, true);
      rd->SetRenderState(RenderState::ZENABLE, RenderState::RS_FALSE);
      rd->SetRenderState(RenderState::CULLMODE, RenderState::CULL_NONE);
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_TRUE);
      rd->SetRenderState(RenderState::SRCBLEND, RenderState::SRC_ALPHA);
      rd->SetRenderState(RenderState::DESTBLEND, RenderState::INVSRC_ALPHA);
      DrawFPS(rd, out);
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_FALSE);
   }

   // R21I (08/12/2026, director: on the Redmi the backdrop of Pokémon was BLACK, on the PC it was right). The alpha of the
   // target is the SHAPE OF THE TABLE: fondo.png writes it (copiaPiena, R21E) and the bagliori read it (SRCBLEND = DST_ALPHA
   // with DESTBLEND = ONE, R21B) — that draw, in DrawLightsPass, is the LAST reader of the target alpha in this file. Outside
   // the table the alpha stays 0, and on Android the window is COMPOSITED with its alpha, so alpha 0 there is BLACK, while on
   // the PC the alpha of the back buffer is ignored. Every draw after the bagliori (flashers, balls, parts, flasher halos) only
   // uses SRC_ALPHA / INVSRC_ALPHA / ONE, so here, at the very end of the 2D frame, the alpha of the whole target is brought
   // back to 1 WITHOUT touching the colour: blending off, a full screen quad and COLORWRITEENABLE = 8, i.e. ONLY the alpha bit
   // (RenderState.h: COLORWRITEENABLE is a 4 bit RGBA mask; RenderState.cpp: bit 8 -> BGFX_STATE_WRITE_A, and bits 1/2/4 ->
   // R/G/B). The pixel shader of that quad (DMDShader.hlsl, ps_main_noDMD_notex, used by DrawRect) returns alpha 1.0, so the
   // alpha is 1 everywhere, the black bars of the fit included, and R/G/B cannot change because their write mask is off.
   {
      rd->SetRenderTarget("Play2D alpha"s, out, true, true); // the target with the picture: never cleared, only its alpha is written
      rd->SetRenderState(RenderState::ZENABLE, RenderState::RS_FALSE);
      rd->SetRenderState(RenderState::CULLMODE, RenderState::CULL_NONE);
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_FALSE);
      rd->SetRenderState(RenderState::COLORWRITEENABLE, (RenderState::RenderStateValue)8); // alpha only
      DrawRect(rd, -1.f, -1.f, 1.f, 1.f, vec4(1.f, 1.f, 1.f, 1.f));
      rd->SetRenderState(RenderState::COLORWRITEENABLE, RenderState::RGBMASK_RGBA); // the mask back as the other passes expect it
      rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_FALSE);
   }
   MisuraFineFotogramma(t_in, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_in).count(), msLogic);
}

}
