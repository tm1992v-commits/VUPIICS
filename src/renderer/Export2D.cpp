// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// Export2D: see Export2D.h

#include "core/stdafx.h"
#include "renderer/RenderView.h"
#include "Export2D.h"
#include "Export2DGroups.h"
#include "Play2DFormat.h"
#include "Export2DWeight.h"
#include "core/vpversion.h"

#include "core/player.h"
#include "parts/ball.h"
#include "parts/flipper.h"
#include "parts/gate.h"
#include "parts/spinner.h"
#include "physics/collideex.h"
#include "physics/PhysicsEngine.h"
#include "parts/light.h"
#include "parts/primitive.h"
#include "physics/hitplunger.h"
#include "physics/PhysicsEngine.h"
#include "parts/plunger.h"
#include "parts/hittarget.h"
#include "parts/bumper.h"
#include "parts/kicker.h"
#include "parts/ramp.h"
#include "parts/rubber.h"
#include "parts/surface.h"
#include "parts/trigger.h"
#include "parts/flasher.h"
#include "physics/hitflipper.h"
#include "math/ModelViewProj.h"
#include "renderer/RenderDevice.h"
#include "renderer/RenderTarget.h"
#include "renderer/Renderer.h"
#include "renderer/Texture.h"
#include "utils/BiffWriter.h"
#include "ui/VPXFileFeedback.h"

#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <ctime>
#include <set>
#include <nlohmann/json.hpp>

#if defined(ENABLE_BGFX)
#include <bgfx/bgfx.h>
#endif

namespace Export2D
{

static std::filesystem::path s_folder;
static int s_enabled = -1; // -1 unknown, 0 off, 1 on
// Step of the baking (VPX_EXPORT2D_PASSO): fondo, palette, luci, pezzi, palla, tutti (the five in a row) or esporta (only
// checks the asset register against the table and says which steps must be redone)
static string s_passo = "tutti"s;
// Group of the export (VPX_EXPORT2D_GRUPPO): empty = the whole table, else one of the preset groups of Export2DGroups.h.
// VPX_EXPORT2D_GRAFICA=0 exports the parts of the group only, with no bake at all (default: with graphics).
static int s_gruppo = -1; // -1 unknown, 0 whole table, 1 group
static string s_gruppoNome;
static int s_grafica = -1; // -1 unknown, 0 without graphics, 1 with graphics
static int s_gruppoCottura = -1; // -1 unknown, 0 no, 1 this run is the graphics bake of the pack of a group
static const char* const PASSI[] = { "fondo", "palette", "luci", "pezzi", "palla" };
static bool Passo(const string& p) { return s_passo == p || (s_passo == "tutti" && p != "esporta"); }
static bool IsMover(const string& kind) { return kind == "spinner" || kind == "cancello"; } // parts with a physical angle
// Parts drawn by state (one number in VPX): bumper ring drop, target drop or hit movement, plunger position
static bool IsState(const string& kind) { return kind == "bumper" || kind == "bersaglio" || kind == "lanciatore" || kind == "trigger"; }
// Parts changed by the table script (2026-12-01, full export): shown / hidden («script»), image swapped by the script
// («script_img», one image per image name written in the script), turned on itself by the script («script_rot», 12
// frames over 360 degrees)
static bool IsScriptKind(const string& kind) { return kind == "script" || kind == "script_img" || kind == "script_rot"; }
// R18H (07/12/2026): parts whose numeric state the GAME REGISTRY saw changing (registro_gioco.json, written by RegistroGioco.cpp
// with VPX_EXPORT2D_PASSO=registra, R18G). The bake makes one pose per value of the interval the field was seen taking, and
// the 2D game reads that same field live and picks the closest pose (see Registro* below).
static bool IsRegistroKind(const string& kind) { return kind == "registro"; }
// R18H: true once the static prepass has been captured and the sprite jobs begin (the parts with poses of the registry are
// kept out of the static prepass, so the poses are their only picture: no double image)
static bool s_spriteStarted = false;
static string PassoDi(const string& kind) { return kind == "flipper" ? "palette"s : (kind == "luce" || kind == "luce_rif" || kind == "luce_rif_p" || kind == "flasher" || kind == "flasher_alone") ? "luci"s : (kind == "riposo" || kind == "trasparente" || IsScriptKind(kind) || IsRegistroKind(kind) || IsMover(kind) || IsState(kind)) ? "pezzi"s : "palla"s; }

#if defined(ENABLE_BGFX)
static std::mutex s_mutex;
enum class State { Idle, Waiting, Done };
static State s_state = State::Idle;
static bgfx::TextureHandle s_colorTex = BGFX_INVALID_HANDLE;
static bgfx::TextureHandle s_depthTex = BGFX_INVALID_HANDLE;
static bgfx::TextureFormat::Enum s_colorFormat = bgfx::TextureFormat::Count;
static bgfx::TextureFormat::Enum s_depthFormat = bgfx::TextureFormat::Count;
static std::vector<uint8_t> s_colorData, s_depthData;
static uint32_t s_readyFrame = 0;
static int s_width = 0, s_height = 0;
static Matrix3D s_view, s_proj;
#endif

bool IsEnabled()
{
   if (s_enabled < 0)
   {
      const char* const v = std::getenv("VPX_EXPORT2D");
      s_enabled = (v && *v) ? 1 : 0;
      // Measurement mode (VPX_MISURA2D, 2026-11-29): no pause either when the window loses the focus (the shots would stop)
      if (const char* const m = std::getenv("VPX_MISURA2D"); m && *m)
         Player::s_ignoreWndFocus = true;
      if (s_enabled)
      {
         s_folder = std::filesystem::path(v);
         if (const char* const ps = std::getenv("VPX_EXPORT2D_PASSO"); ps && *ps)
            s_passo = ps;
         // The baking must not pause when the window loses the focus: VPX would stop the script timers that move decorations
         Player::s_ignoreWndFocus = true;
      }
   }
   return s_enabled == 1;
}

const std::filesystem::path& GetOutputFolder()
{
   IsEnabled();
   return s_folder;
}

const string& GetGroup()
{
   if (s_gruppo < 0)
   {
      s_gruppo = 0;
      if (const char* const v = std::getenv("VPX_EXPORT2D_GRUPPO"); v && *v)
      {
         s_gruppoNome = v;
         s_gruppo = 1;
         PLOGI << "Export2D: group export requested: " << s_gruppoNome;
      }
   }
   return s_gruppoNome;
}

bool GroupWithGraphics()
{
   if (s_grafica < 0)
   {
      const char* const v = std::getenv("VPX_EXPORT2D_GRAFICA"); // 0 = without graphics; anything else (or unset) = with graphics
      s_grafica = (v && *v && string(v) == "0") ? 0 : 1;
   }
   return s_grafica == 1;
}

// Export 2D of a preset group (VPX_EXPORT2D_GRUPPO): the group folder is written here, at the start of the table
// session, and the player closes at once (the whole table is never baked). VPX_EXPORT2D_GRAFICA=0 writes the pack of the
// group only; with graphics the pack is followed by the standard Export 2D bake of the pack (ExportGroupWithGraphics,
// steps tutti and esporta in new runs of this program). A whole table export, or the bake of the pack of a group, goes
// on as usual.
void ExportGroupOnStart(PinTable* table)
{
   if (!IsEnabled() || table == nullptr || GetGroup().empty())
      return;
   // The graphics bake of the pack of the group (the table in play is the pack): the normal bake runs on it
   if (IsGroupBake())
      return;
   PinTable* const design = table->m_liveBaseTable ? table->m_liveBaseTable : table;
   const std::filesystem::path folder = Export2DGroups::GroupFolder(design->m_filename, GetGroup());
   const bool withGraphics = GroupWithGraphics();
   const Export2DGroups::ExportResult result = withGraphics ? Export2DGroups::ExportGroupWithGraphics(design, GetGroup(), folder)
                                                            : Export2DGroups::ExportGroup(design, GetGroup(), folder, false);
   if (!result.ok)
      PLOGE << "Export2D: group '" << GetGroup() << "' NOT exported: " << result.error;
   // Nothing more is baked in this run: the export is off (no static prepass captured of the whole table, no sprite
   // jobs, no work folder of the table)
   s_enabled = 0;
   if (g_pplayer)
      g_pplayer->SetCloseState(Player::CloseState::CS_CLOSE_APP);
}

// ---------------------------------------------------------------------------------------------------------------------
// Fingerprints of the asset register: tell which baked images must be redone after a change of the table

static constexpr uint64_t FNV_START = 1469598103934665603ull;

static uint64_t Fnv(const void* data, size_t size, uint64_t h = FNV_START)
{
   const uint8_t* const p = static_cast<const uint8_t*>(data);
   for (size_t i = 0; i < size; i++)
      h = (h ^ p[i]) * 1099511628211ull;
   return h;
}

static string HexId(uint64_t h)
{
   char buf[17];
   snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
   return buf;
}

// The table as designed (the played one may be a shallow copy the script modifies)
static PinTable* DesignTable()
{
   PinTable* const t = g_pplayer ? g_pplayer->m_ptable : nullptr;
   return (t && t->m_liveBaseTable) ? t->m_liveBaseTable : t;
}

bool IsGroupBake()
{
   if (GetGroup().empty())
      return false;
   if (s_gruppoCottura < 0)
   {
      const char* const v = std::getenv("VPX_EXPORT2D_GRUPPO_COTTURA"); // set by Export2DGroups::BakeGroup
      s_gruppoCottura = (v && *v && string(v) != "0") ? 1 : 0;
   }
   if (s_gruppoCottura == 1)
      return true;
   const PinTable* const t = DesignTable();
   return t != nullptr && Export2DGroups::IsGroupPackFolder(t->m_filename, GetGroup());
}

// Fingerprint of a part = its data as written in the .vpx + the original data of the images and materials it names.
// A name found by mistake inside other data only adds data to the fingerprint (a redo too many, never one missing).
static string ComputeFingerprint(PinTable* table, IEditable* part)
{
   InMemStream stream;
   BiffWriter writer(&stream, nullptr);
   part->Save(writer, false);
   uint64_t h = Fnv(stream.Data(), stream.Size());
   const string bytes(reinterpret_cast<const char*>(stream.Data()), stream.Size());
   for (const Texture* img : table->GetImageList())
      if (!img->GetName().empty() && bytes.find(img->GetName()) != string::npos)
      {
         h = Fnv(img->GetName().data(), img->GetName().size(), h);
         h = Fnv(img->GetFileRaw(), img->GetFileSize(), h);
      }
   for (Material* mat : table->GetMaterialList())
      if (!mat->m_name.empty() && bytes.find(mat->m_name) != string::npos)
      {
         InMemStream ms;
         BiffWriter mw(&ms, nullptr);
         mat->Save(mw, false);
         h = Fnv(ms.Data(), ms.Size(), h);
      }
   return HexId(h);
}

// Part added to the table by the running player session (the implicit playfield mesh, the balls the script creates in
// its init events...): it is not part of the table as written in the file, it has no fingerprint in the file and the
// moment it appears changes from run to run (a ball created before or after the asset register is taken). The asset
// register leaves these parts out, or a whole table bake would randomly ask to redo everything for a ball of the game.
static bool IsSessionObject(const IEditable* const part)
{
   const PinTable* const t = g_pplayer ? g_pplayer->m_ptable : nullptr;
   return t != nullptr && part != nullptr && t->IsPlayerSessionObject(part);
}

// Taken before the script starts (it changes timers, lights, decorations...): the table as it is in the file
static std::map<string, string> s_startFingerprints;
static string s_startScript;

void SnapshotFingerprints(PinTable* table)
{
   if (!IsEnabled() || !table)
      return;
   PinTable* const design = table->m_liveBaseTable ? table->m_liveBaseTable : table;
   s_startFingerprints.clear();
   for (IEditable* part : design->GetParts())
      if (part->GetItemType() != eItemTimer && !IsSessionObject(part)) // timers draw nothing, session objects are not in the file
         s_startFingerprints[part->GetName()] = ComputeFingerprint(design, part);
   s_startScript = HexId(Fnv(design->m_script_text.data(), design->m_script_text.size()));
   PLOGI << "Export2D: fingerprints of " << s_startFingerprints.size() << " parts taken before the script starts";
}

static string PartFingerprint(const string& name)
{
   const auto it = s_startFingerprints.find(name);
   return it != s_startFingerprints.end() ? it->second : string();
}

static string ScriptFingerprint() { return s_startScript; }

#if defined(ENABLE_BGFX)
static uint32_t BytesPerPixel(bgfx::TextureFormat::Enum f)
{
   switch (f)
   {
   case bgfx::TextureFormat::RGBA16F: return 8;
   case bgfx::TextureFormat::RGBA32F: return 16;
   case bgfx::TextureFormat::RGBA8:
   case bgfx::TextureFormat::BGRA8:
   case bgfx::TextureFormat::RGB10A2:
   case bgfx::TextureFormat::D32F:
   case bgfx::TextureFormat::D24S8: return 4;
   default: return 0;
   }
}

static const char* FormatName(bgfx::TextureFormat::Enum f)
{
   switch (f)
   {
   case bgfx::TextureFormat::RGBA16F: return "RGBA16F";
   case bgfx::TextureFormat::RGBA32F: return "RGBA32F";
   case bgfx::TextureFormat::RGBA8: return "RGBA8";
   case bgfx::TextureFormat::BGRA8: return "BGRA8";
   case bgfx::TextureFormat::RGB10A2: return "RGB10A2";
   case bgfx::TextureFormat::D32F: return "D32F";
   case bgfx::TextureFormat::D24S8: return "D24S8";
   default: return "unknown";
   }
}

static float HalfToFloat(uint16_t h)
{
   const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
   float v;
   if (e == 0) v = std::ldexp((float)m, -24);
   else if (e == 31) v = m ? NAN : INFINITY;
   else v = std::ldexp((float)(m | 0x400), (int)e - 25);
   return s ? -v : v;
}

static void WriteRaw(const std::filesystem::path& p, const std::vector<uint8_t>& data)
{
   std::ofstream f(p, std::ios::binary | std::ios::trunc);
   f.write(reinterpret_cast<const char*>(data.data()), data.size());
}

static void WriteMatrix(std::ofstream& f, const char* name, const Matrix3D& m, bool last)
{
   f << "  \"" << name << "\": [";
   for (int i = 0; i < 4; i++)
      for (int j = 0; j < 4; j++)
         f << m.m[i][j] << ((i == 3 && j == 3) ? "" : ", ");
   f << "]" << (last ? "\n" : ",\n");
}

// Preview: simple Reinhard tonemap + sRGB, only to look at the export (the runtime uses the raw data)
static void WritePreview(const std::filesystem::path& p)
{
   auto tex = BaseTexture::Create(s_width, s_height, BaseTexture::SRGBA);
   if (!tex)
      return;
   uint8_t* out = static_cast<uint8_t*>(tex->data());
   const uint32_t bpp = BytesPerPixel(s_colorFormat);
   for (int i = 0; i < s_width * s_height; i++)
   {
      float c[3] = { 0.f, 0.f, 0.f };
      const uint8_t* px = s_colorData.data() + (size_t)i * bpp;
      if (s_colorFormat == bgfx::TextureFormat::RGBA16F)
         for (int k = 0; k < 3; k++) c[k] = HalfToFloat(reinterpret_cast<const uint16_t*>(px)[k]);
      else if (s_colorFormat == bgfx::TextureFormat::RGBA32F)
         for (int k = 0; k < 3; k++) c[k] = reinterpret_cast<const float*>(px)[k];
      else if (s_colorFormat == bgfx::TextureFormat::RGBA8 || s_colorFormat == bgfx::TextureFormat::BGRA8)
         for (int k = 0; k < 3; k++) c[k] = px[k] / 255.f;
      for (int k = 0; k < 3; k++)
      {
         float v = c[k] / (1.f + c[k]);
         v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
         out[i * 4 + k] = (uint8_t)std::clamp(v * 255.f + 0.5f, 0.f, 255.f);
      }
      out[i * 4 + 3] = 255;
   }
   tex->Save(p);
}

static void WriteFiles()
{
   std::error_code ec;
   std::filesystem::create_directories(s_folder, ec);
   WriteRaw(s_folder / "fondo_colore.bin", s_colorData);
   WriteRaw(s_folder / "fondo_profondita.bin", s_depthData);
   WritePreview(s_folder / "fondo_anteprima.png");
   std::ofstream f(s_folder / "fondo.json", std::ios::trunc);
   f << "{\n";
   f << "  \"formato_versione\": 1,\n";
   f << "  \"larghezza\": " << s_width << ",\n";
   f << "  \"altezza\": " << s_height << ",\n";
   f << "  \"formato_colore\": \"" << FormatName(s_colorFormat) << "\",\n";
   f << "  \"formato_profondita\": \"" << FormatName(s_depthFormat) << "\",\n";
   f << "  \"byte_colore\": " << s_colorData.size() << ",\n";
   f << "  \"byte_profondita\": " << s_depthData.size() << ",\n";
   f << "  \"origine_y\": \"" << (bgfx::getCaps()->originBottomLeft ? "basso" : "alto") << "\",\n";
   // R21J (08/12/2026): the table's own rectangle (the declared edges, properties Width / Height with left = top = 0),
   // so the framing that fills the screen can be computed from this camera alone (strumenti/stato_inquadratura.py)
   f << "  \"tavolo\": [" << (g_pplayer ? g_pplayer->m_ptable->m_right - g_pplayer->m_ptable->m_left : 0.f) << ", "
     << (g_pplayer ? g_pplayer->m_ptable->m_bottom - g_pplayer->m_ptable->m_top : 0.f) << "],\n";
   f << "  \"fascia_alto\": " << (g_pplayer ? RenderView::GetPlayfieldTopBand(g_pplayer->m_ptable) : 0.f) << ",\n"; // parte alta libera per il tabellone
   WriteMatrix(f, "view", s_view, false);
   WriteMatrix(f, "proj", s_proj, true);
   f << "}\n";
   PLOGI << "Export2D: static prepass saved to " << PathToUTF8(s_folder);
}

// ---------------------------------------------------------------------------------------------------------------------
// Sprite baking of the moving parts

struct SpriteJob
{
   IEditable* part;
   string name;
   string kind;
   int step;     // -1 = probe job (no image: snapshot of the primitives to find the ones linked to the part)
   float value;  // flipper: angle (radians)
   int group;    // index in s_groups: the part and the parts the script moves with it
   // Flat background drawn behind the part (R16Z, 06/12/2026): 0 = the normal scene, 1 = black, 2 = white. A see-through
   // part is captured twice on black and on white, so that its real transmission is measured instead of guessed from the
   // material opacity (see trasparenza.bin)
   int bg = 0;
   // R18D (07/12/2026): the skirt of the pose of a bumper (VPX tilts it on a hit, Bumper::UpdateSkirt). The two angles are
   // read BACK from the bumper after the hit position was given to it, so what is written in play2d.json is exactly the
   // m_rotx / m_roty the game will have, not a second copy of VPX's trigonometry (see BumperPoses)
   bool skirtTilted = false;
   float skirtHitX = 0.f, skirtHitY = 0.f; // hit position, offset from the bumper centre (VPU)
   float skirtRotX = 0.f, skirtRotY = 0.f; // the tilt VPX produced (degrees)
   // R18H (07/12/2026): index of the pose of the GAME REGISTRY this job shows (-1 = not a registry job): the values of every
   // field of the part for that pose are in s_registroPose[job.group]
   int posaRegistro = -1;
   // R20D (07/12/2026): a light is cooked with the colours the game registry saw on it (Color / ColorFull): a light with
   // several colours gets one image per colour, so the 2D game can pick the image of the colour the light has NOW.
   int colore = -1, colorePieno = -1;
   // R20D: appearance of the ball of this job (index in s_pallaVarianti), -1 = not a ball job
   int pallaVariante = -1;
};
struct SpriteGroup
{
   IEditable* part;
   std::vector<std::vector<float>> probes; // primitive transforms at the probe states
   std::vector<IEditable*> drawn;          // parts rendered for the images (the part if visible + the linked primitives)
   // Linked primitives driven by the baking itself (not by the script): their transform at the 'down' and 'up' probes
   std::vector<size_t> linkIdx;
   std::vector<std::vector<float>> linkDown, linkUp;
   bool resolved = false;
};
static std::vector<SpriteGroup> s_groups;
static int s_restGroup = -1; // group of the rest layer: transparent parts are baked only when they are in it
// Opacity of a part seen from above (2026-12-03, transparency map): the material alpha VPX uses when it draws the part
// (Shader: alpha = opacity active ? opacity : 1). 1 = opaque or not visible. Only ramps, walls (top), primitives and
// rubbers: the parts of the rest layer that can be see-through. It only SELECTS the see-through parts and is the value
// the export falls back to when the measured transmission is missing (R16Z, 06/12/2026): the transparency VPX really
// draws also holds the alpha of the image and the fresnel of the edges, so trasparenza.bin now uses the measured T.
static float PartOpacity(IEditable* part)
{
   string mat;
   bool visible = false;
   switch (part->GetItemType())
   {
   case eItemRamp: { const Ramp* const r = static_cast<Ramp*>(part); visible = r->m_d.m_visible; mat = r->m_d.m_szMaterial; break; }
   case eItemSurface: { const Surface* const s = static_cast<Surface*>(part); visible = s->m_d.m_topBottomVisible; mat = s->m_d.m_szTopMaterial; break; }
   case eItemPrimitive: { const Primitive* const p = static_cast<Primitive*>(part); visible = p->m_d.m_visible; mat = p->m_d.m_szMaterial; break; }
   case eItemRubber: { const Rubber* const r = static_cast<Rubber*>(part); visible = r->m_d.m_visible; mat = r->m_d.m_szMaterial; break; }
   default: return 1.f;
   }
   const Material* const m = visible ? g_pplayer->m_ptable->GetMaterial(mat) : nullptr;
   if (!m || !m->m_bOpacityActive)
      return 1.f;
   return std::clamp(m->m_fOpacity, 0.f, 1.f);
}

// R21J (08/12/2026): is the part actually drawn by the renderer? The very visibility flags PartOpacity reads (a part
// that is not visible is not drawn, so it must not widen the rectangle of the table either). Types without such a flag
// (walls' sides, lights, bumpers, flippers, plungers, triggers, decals...) are drawn and return true.
static bool PartShown(IEditable* part)
{
   switch (part->GetItemType())
   {
   case eItemRamp: return static_cast<Ramp*>(part)->m_d.m_visible;
   case eItemSurface: return static_cast<Surface*>(part)->m_d.m_topBottomVisible;
   case eItemPrimitive: return static_cast<Primitive*>(part)->m_d.m_visible;
   case eItemRubber: return static_cast<Rubber*>(part)->m_d.m_visible;
   case eItemFlasher: return static_cast<Flasher*>(part)->m_d.m_isVisible;
   default: return true;
   }
}

// Does a see-through part VEIL the ball in VPX? (R17B, 07/12/2026, regression fixed) The answer decides the factor the
// ball gets in trasparenza.bin, which must be the same veil the part puts on the table (the measured T, written to
// velo.bin). A part with an active material opacity is drawn by the DYNAMIC pass only (ramp.cpp:805-806: skipped when
// STATIC_ONLY, drawn when DYNAMIC_ONLY on an opacity active material; the same rule in primitive.cpp and surface.cpp), so
// it is never part of the static prepass that lies behind the ball. The ball is an opaque command (ball.cpp:509 passes
// isTransparent false and ball.cpp:460 makes it write the depth) and the command sort puts every transparent after every
// opaque (RenderPass.cpp:111-126): the plastic is blended OVER the ball's pixels, and VPX does not make it write a depth
// that hides the ball either (that is why the baking has to force it, see s_forceDepth, «the ball passes under them»).
// Therefore a see-through part in front of the ball lets exactly its measured transmission T through, exactly like it
// does for the playfield and the inserts. The old R16Z rule «the ball is drawn over every active-opacity part» was based
// on a wrong 0.89 contrast measurement: the per-pixel transmission measured by the renderer is the correct ball factor.
// An OPAQUE part of the same layer would hide the ball (it is in the prepass, whose depth is kept): that case is already
// handled by distanza_opaca.bin, not by this function.
static bool PartHidesBall(IEditable* part) { return true; }

static std::vector<Primitive*> s_primitives;
static std::map<IEditable*, std::pair<float, float>> s_flipperAngles; // original start / end angles
static std::map<IEditable*, float> s_moverRest; // spinners and gates: angle at rest (held there while baking the others)
static std::map<IEditable*, float> s_stateRest; // bumpers, targets, plunger: state at rest (held there while baking the others)

static void SetPartState(IEditable* part, float v)
{
   switch (part->GetItemType())
   {
   case eItemBumper:
      if (BumperHitCircle* const hc = static_cast<Bumper*>(part)->GetHitCircle())
      {
         hc->m_bumperanim_ringAnimOffset = v;
         hc->m_bumperanim_hitEvent = false;
      }
      break;
   case eItemHitTarget: static_cast<HitTarget*>(part)->SetAnimOffsetForExport2D(v); break;
   case eItemTrigger: static_cast<Trigger*>(part)->SetAnimOffsetForExport2D(v); break;
   case eItemPlunger:
      if (HitPlunger* const hp = static_cast<Plunger*>(part)->GetHitPlunger())
      {
         hp->m_plungerMover.m_pos = v;
         hp->m_plungerMover.m_speed = 0.f;
      }
      break;
   default: break;
   }
}
static int s_stepsSpinner = 24, s_stepsGate = 12;
static std::vector<Light*> s_lights;
static std::vector<Vertex3Ds> s_ballPos; // ball baking positions (playfield)
// R20D (07/12/2026): the APPEARANCES of the ball the game registry saw («tavolo|Palla» = "image|decalmode|decal"). In VPX the
// ball takes those three from the table when it is created, so a bake that draws always the same ball draws the wrong one as
// soon as the script changes the table. Variant 0 is the appearance the table has now: it is the one of every bake before
// R20D and must stay FIRST (byte for byte the same images, so an older Play2D keeps working).
struct PallaVariante
{
   string immagine, decal;
   bool decalMode = false;
};
static std::vector<PallaVariante> s_pallaVarianti;
static void LeggiVariantiPalla(); // R20D: defined below, used by the jobs of the ball
static Ball* s_bakeBall = nullptr;
static bool WriteEditorInfo(const std::filesystem::path& out);
static void FotoPixel(const Vertex3Ds& v, double& px, double& py); // table point -> baked pixel (defined with the photo test below)
static std::vector<float> s_firstSnapshot;   // primitives at the start of the sprite phase
static std::vector<bool> s_everMoved;        // primitives that moved at any time during the baking (never in the rest layer)
static constexpr int WAIT_PROBE = 30;        // probes wait longer: scripts may move decorations from timers
static int s_waitFrames = 0;
static constexpr int WAIT_FRAMES = 4; // frames for the script to follow the new state before capturing
static bool s_retrying = false;       // the current job came out empty once and is being redone, waiting longer

enum class SPhase { Off, Build, Ready, Capturing, Done };
static SPhase s_sphase = SPhase::Off;
static std::vector<SpriteJob> s_jobs;
static size_t s_jobIdx = 0;
static IEditable* s_onlyPart = nullptr; // part of the current job (sprite baking in progress)
static std::vector<IEditable*> s_drawn;  // parts rendered for the current job
// R21K (08/12/2026): a primitive with «Static Rendering» is drawn ONLY in the static prepass (primitive.cpp: «isDynamicOnly
// && m_dStaticRendering» -> return) while a sprite job draws only the DYNAMIC pass over the prepass: such a part came out
// EMPTY (on Pokemon the wings of Charizard, CEW, had a 0x0 sprite, so the 2D game had no wings at all). While a part is
// baked for its own image the flag is turned off, so the renderer really draws it in the job frame, and it is put back.
static Primitive* s_dinamicaSforzata = nullptr;
static void ForzaDinamica(IEditable* part)
{
   if (s_dinamicaSforzata != nullptr)
   {
      s_dinamicaSforzata->m_d.m_staticRendering = true;
      s_dinamicaSforzata = nullptr;
   }
   if (part == nullptr || part->GetItemType() != eItemPrimitive)
      return;
   Primitive* const pr = static_cast<Primitive*>(part);
   if (pr->m_d.m_staticRendering)
   {
      pr->m_d.m_staticRendering = false;
      s_dinamicaSforzata = pr;
   }
}
static bool s_captureFrame = false;
static bgfx::TextureHandle s_sColorTex = BGFX_INVALID_HANDLE, s_sDepthTex = BGFX_INVALID_HANDLE;
static bgfx::TextureFormat::Enum s_sColorFormat = bgfx::TextureFormat::Count, s_sDepthFormat = bgfx::TextureFormat::Count;
static std::vector<uint8_t> s_sColorData, s_sDepthData;
static uint32_t s_sReadyFrame = UINT32_MAX;
static int s_sWidth = 0, s_sHeight = 0;
static std::vector<float> s_prepassDepth;
static std::vector<uint8_t> s_lightRef; // whole table with every part at rest and all lights off: lights are measured against it
// Reference of the PAIR (06/12/2026): the frame with everything off captured right before a part, so that the
// difference holds only that part even when the table script moves the table between two jobs (the MIB lightshow).
// OFF by default (R16Q, 06/12/2026): they are taken only with VPX_EXPORT2D_COPPIE=1. Without it no «luce_rif_p» job is
// queued and every sprite file holds 8 bytes per pixel (the same bake as R16G3).
static std::vector<uint8_t> s_pairRef;
static bool s_pairValid = false;
static bool CoppieAccese()
{
   static const bool acceso = [] { const char* const v = std::getenv("VPX_EXPORT2D_COPPIE"); return v && *v == '1'; }();
   return acceso;
}
// Flashers changed by the table script (R16J, 2026-12-06): property the script writes -> they cannot be baked as one image
static std::map<string, std::set<string>> s_flaProps;
static bool s_flaPropsRead = false;
static bool s_forceDepth = false; // depth only capture of the parts at rest
// Photo test of the ball under the see-through parts (R17A, 07/12/2026): while it runs every part whose material has an
// active opacity (i.e. every part that could veil the ball) is not drawn, so the same point can be photographed with and
// without them in front of the ball. Never set by the baking itself.
static bool s_fotoNascondi = false;
// Transmission of the see-through parts MEASURED with the VPX renderer (R16Z, 06/12/2026): each see-through part is
// captured twice over a flat known background (black, then white), so that for every pixel it covers
// T = mean over the 3 channels of (white - black) / (background white - background black). This is exact by construction:
// it holds the alpha of the image, the material opacity, the fresnel of the edges (GeometricOpacity in BasicShader) and
// the lighting, which the old guess (1 - material opacity) could not see.
static int s_bgKind = 0;                     // flat background of the current job: 0 none, 1 black, 2 white
static bool s_bgApplied = false;             // the flat background was really opened in this frame (reset every frame)
static bool s_captureBgOk = false;           // ... and it was there in the frame whose capture is being read back
static std::vector<uint8_t> s_blackCapture;  // colour of the black capture (RGBA16F, as the sprite buffers)
static std::vector<uint8_t> s_blackDepth;    // depth of the black capture (D32F): the pixels the part covers
static int s_blackStep = -1;                 // step of the see-through part whose black capture is held
static bool s_blackBgOk = false;             // the black capture really had the flat background behind the part
static std::map<string, string> s_spritesJson; // step -> sprite list being written (sprite_<step>.json)
static std::map<string, int> s_spritesWritten;
static string s_fondoId, s_visualeId;          // fingerprints of the current static prepass (depth) and view
static int s_stepsFlipper = 24;

static float DepthValue(const uint8_t* data, bgfx::TextureFormat::Enum fmt, size_t i)
{
   if (fmt == bgfx::TextureFormat::D32F)
      return reinterpret_cast<const float*>(data)[i];
   if (fmt == bgfx::TextureFormat::D24S8)
      return (float)(reinterpret_cast<const uint32_t*>(data)[i] & 0xFFFFFFu) / 16777215.f;
   return 1.f;
}

static void UpdateRegister();

static void StartSpritePhase()
{
   s_spriteStarted = true; // R18H: from now on the static prepass is done and the parts of the registry may be drawn again
   const char* const v = std::getenv("VPX_EXPORT2D_SPRITE");
   if (v && *v == '0')
   {
      UpdateRegister();
      if (g_pplayer)
         g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   if (const char* const n = std::getenv("VPX_EXPORT2D_PASSI"); n && *n)
      s_stepsFlipper = std::clamp(std::atoi(n), 2, 128);
   // Old measured transmissions are dropped (R16Z, 06/12/2026): a file left by an earlier run must never be used by a
   // bake that did not measure its part again (the final bake falls back to the material opacity when one is missing)
   if (Passo("pezzi"))
   {
      std::error_code ec;
      const std::filesystem::path dir = s_folder / "sprite/pezzi";
      if (std::filesystem::is_directory(dir, ec))
         for (const auto& e : std::filesystem::directory_iterator(dir, ec))
            if (e.path().filename().string().rfind("trasparenza_T_", 0) == 0)
               std::filesystem::remove(e.path(), ec);
   }
   s_prepassDepth.resize((size_t)s_width * s_height);
   for (size_t i = 0; i < s_prepassDepth.size(); i++)
      s_prepassDepth[i] = DepthValue(s_depthData.data(), s_depthFormat, i);
   std::lock_guard lock(s_mutex);
   s_sphase = SPhase::Build;
}

static std::vector<float> SnapshotPrimitives()
{
   std::vector<float> v;
   v.reserve(s_primitives.size() * 16);
   for (const Primitive* p : s_primitives)
   {
      v.push_back(p->m_d.m_vPosition.x);
      v.push_back(p->m_d.m_vPosition.y);
      v.push_back(p->m_d.m_vPosition.z);
      v.push_back(p->m_d.m_vSize.x);
      v.push_back(p->m_d.m_vSize.y);
      v.push_back(p->m_d.m_vSize.z);
      for (int k = 0; k < 9; k++)
         v.push_back(p->m_d.m_aRotAndTra[k]);
      v.push_back(p->m_d.m_visible ? 1.f : 0.f);
   }
   return v;
}

static void TrackMovingPrimitives()
{
   const std::vector<float> now = SnapshotPrimitives();
   if (s_firstSnapshot.size() != now.size())
   {
      s_firstSnapshot = now;
      s_everMoved.assign(s_primitives.size(), false);
      return;
   }
   for (size_t i = 0; i < s_primitives.size(); i++)
      if (!s_everMoved[i])
         for (int k = 0; k < 16; k++)
            if (fabsf(now[i * 16 + k] - s_firstSnapshot[i * 16 + k]) > 1e-4f)
            {
               s_everMoved[i] = true;
               PLOGI << "Export2D: primitive '" << s_primitives[i]->GetName() << "' moves during the baking";
               break;
            }
}

// Parts the TABLE SCRIPT shows / hides or drops / raises (2026-11-29, point C of the editor plan): «NAME.Visible = …» or
// «NAME.IsDropped = …» anywhere in the script, also through «For Each x In COLLECTION … x.Visible = … Next». Each one gets
// its own images (shown, hidden) even when it is invisible at the start, and stays out of the rest layer: the 2D game
// switches it. The same rule for every table: only the script text is read, nothing of it is run here. Lights and the
// parts with their own images (flippers, spinners, gates, bumpers, targets, plunger) keep their own baking. Parts drawn
// in the static prepass never change on screen in VPX either: their images come out empty and they are left out.
struct ScriptPart
{
   IEditable* part;
   bool visible = false, dropped = false, collidable = false; // properties the script writes
   bool startVisible = true, startDropped = false, startCollidable = true;
   // 2026-12-01 (full export): properties that MOVE the part (RotX, TransY…) and image names the script gives it
   std::vector<string> moved;
   std::vector<string> images;
   string imageProp;                 // "Image" or "ImageA" (the property the script writes)
   string startImage;
   std::map<string, float> startMoved;
   string spinProp;                  // RotX / RotY: the part turns on itself (frames), "" = moved as one image by the game
};
static std::vector<ScriptPart> s_scriptParts;

// R21O (08/12/2026): a part the table script MOVES in X / Y / Z — the primitive properties X, Y, Z (on Pokemon the chosen
// one appears, rises on the elevator and walks between the WildWall walls). VPX moves the primitive itself, so there is no
// single pose to bake, and the run of Z alone (−119 → 20, two units at a time) needs more poses than the declared cap. As
// R20D does for the moving lights, the part is baked ONCE at a REFERENCE POSE («rif», the place where the script shows it)
// and the 2D game translates the image to the live position with the camera of the bake. Nothing here names a table or a part.
struct ParteMobile
{
   IEditable* part = nullptr;
   float rif[3] = { 0.f, 0.f, 0.f };    // X, Y, Z where the image is baked
   float riposo[3] = { 0.f, 0.f, 0.f }; // X, Y, Z of the part in the .vpx (every other image is baked with it)
   bool visibile0 = false;              // Visible of the part in the .vpx
   string origine;                      // where «rif» comes from: "script" / "registro" / "riposo del .vpx"
};
static std::vector<ParteMobile> s_mobili;
static ParteMobile* MobileDi(IEditable* const part)
{
   for (ParteMobile& m : s_mobili)
      if (m.part == part)
         return &m;
   return nullptr;
}

static IDispatch* PartDispatch(IEditable* part) { return part && part->GetIScriptable() ? part->GetIScriptable()->GetIDispatch() : nullptr; }

static bool GetBoolProp(IEditable* part, const wchar_t* name, bool& out)
{
   IDispatch* const d = PartDispatch(part);
   DISPID id;
   LPOLESTR n = const_cast<LPOLESTR>(name);
   if (!d || FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return false;
   DISPPARAMS none = { nullptr, nullptr, 0, 0 };
   VARIANT v;
   VariantInit(&v);
   if (FAILED(d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYGET, &none, &v, nullptr, nullptr)) || V_VT(&v) != VT_BOOL)
      return false;
   out = V_BOOL(&v) != VARIANT_FALSE;
   return true;
}

static void SetBoolProp(IEditable* part, const wchar_t* name, bool val)
{
   IDispatch* const d = PartDispatch(part);
   DISPID id;
   LPOLESTR n = const_cast<LPOLESTR>(name);
   if (!d || FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return;
   VARIANT a;
   VariantInit(&a);
   V_VT(&a) = VT_BOOL;
   V_BOOL(&a) = val ? VARIANT_TRUE : VARIANT_FALSE;
   DISPID put = DISPID_PROPERTYPUT;
   DISPPARAMS prm = { &a, &put, 1, 1 };
   d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYPUT, &prm, nullptr, nullptr, nullptr);
}

static bool GetVariantProp(IEditable* part, const wchar_t* name, VARIANT& out)
{
   IDispatch* const d = PartDispatch(part);
   DISPID id;
   LPOLESTR n = const_cast<LPOLESTR>(name);
   VariantInit(&out);
   if (!d || FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return false;
   DISPPARAMS none = { nullptr, nullptr, 0, 0 };
   return SUCCEEDED(d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYGET, &none, &out, nullptr, nullptr));
}

static void SetVariantProp(IEditable* part, const wchar_t* name, VARIANT& val)
{
   IDispatch* const d = PartDispatch(part);
   DISPID id;
   LPOLESTR n = const_cast<LPOLESTR>(name);
   if (!d || FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return;
   DISPID put = DISPID_PROPERTYPUT;
   DISPPARAMS prm = { &val, &put, 1, 1 };
   d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYPUT, &prm, nullptr, nullptr, nullptr);
}

static std::wstring Wide(const string& s) { return std::wstring(s.begin(), s.end()); }

static float GetFloatProp(IEditable* part, const string& name, float def = 0.f)
{
   VARIANT v;
   if (!GetVariantProp(part, Wide(name).c_str(), v))
      return def;
   VARIANT r;
   VariantInit(&r);
   const float f = SUCCEEDED(VariantChangeType(&r, &v, 0, VT_R4)) ? V_R4(&r) : def;
   VariantClear(&v);
   return f;
}

static void SetFloatProp(IEditable* part, const string& name, float f)
{
   VARIANT v;
   VariantInit(&v);
   V_VT(&v) = VT_R4;
   V_R4(&v) = f;
   SetVariantProp(part, Wide(name).c_str(), v);
}

static string GetStringProp(IEditable* part, const string& name)
{
   VARIANT v;
   if (!GetVariantProp(part, Wide(name).c_str(), v) || V_VT(&v) != VT_BSTR || !V_BSTR(&v))
      return string();
   const std::wstring w(V_BSTR(&v));
   VariantClear(&v);
   return string(w.begin(), w.end());
}

static void SetStringProp(IEditable* part, const string& name, const string& s)
{
   VARIANT v;
   VariantInit(&v);
   V_VT(&v) = VT_BSTR;
   V_BSTR(&v) = SysAllocString(Wide(s).c_str());
   SetVariantProp(part, Wide(name).c_str(), v);
   VariantClear(&v);
}

// R21O (08/12/2026): X / Y / Z are the primitive properties a table script moves a 3D model with (put_X/put_Y/put_Z of
// Primitive = m_vPosition); they move the part without turning it, like the Trans* of the other parts
static const char* const MOVE_PROPS[] = { "rotx", "roty", "rotz", "transx", "transy", "transz", "objrotx", "objroty", "objrotz", "x", "y", "z" };
static const char* const ASSI[3] = { "X", "Y", "Z" };

// R21O (08/12/2026): where the game registry saw a primitive while it was VISIBLE — the fallback reference pose for a script
// that shows a part without writing its position. The events are read in order (the registry writes the changes) and the
// values of X / Y / Z are kept as they are; every time Visible is seen at 1 they are a candidate, and the HIGHEST Z wins,
// because a part below the playfield is not visible at all: the place it is shown at is the highest one it takes. The file
// is read once; no file, or no such part in it, means «no pose from the registry».
static bool RifDelRegistro(const string& nome, float rif[3])
{
   static nlohmann::json j;
   static bool letto = false;
   if (!letto)
   {
      letto = true;
      const std::filesystem::path p = s_folder / "registro_gioco.json";
      std::error_code ec;
      if (std::filesystem::exists(p, ec))
         try
         {
            std::ifstream f(p);
            f >> j;
         }
         catch (const std::exception&)
         {
            j = nlohmann::json::object();
         }
   }
   if (!j.contains("eventi") || !j["eventi"].is_array())
      return false;
   float x = 0.f, y = 0.f, z = 0.f;
   int mask = 0;
   bool trovato = false;
   for (const auto& e : j["eventi"])
   {
      if (e.value("pezzo", ""s) != nome)
         continue;
      const string campo = e.value("campo", ""s), v = e.value("valore", ""s);
      if (campo == "X")
      {
         x = (float)atof(v.c_str());
         mask |= 1;
      }
      else if (campo == "Y")
      {
         y = (float)atof(v.c_str());
         mask |= 2;
      }
      else if (campo == "Z")
      {
         z = (float)atof(v.c_str());
         mask |= 4;
      }
      else if (campo == "Visible" && v == "1" && mask == 7)
         if (!trovato || z > rif[2])
         {
            rif[0] = x;
            rif[1] = y;
            rif[2] = z;
            trovato = true;
         }
   }
   return trovato;
}

// R21O: a part has to be baked at a reference pose. The script text wins (rifScripto: the numbers the script writes where it
// shows the part), then the game registry (RifDelRegistro), then the pose of the .vpx. An entry already obtained from the
// script is never overwritten by the registry: the text is the more precise of the two.
static void AggiungiMobile(IEditable* const part, const float* const rifScripto)
{
   if (!part || part->GetItemType() != eItemPrimitive)
      return;
   ParteMobile* m = MobileDi(part);
   if (m && m->origine == "script" && rifScripto == nullptr)
      return;
   if (!m)
   {
      s_mobili.push_back(ParteMobile { part });
      m = &s_mobili.back();
      for (int k = 0; k < 3; k++)
         m->riposo[k] = GetFloatProp(part, ASSI[k]);
      GetBoolProp(part, L"Visible", m->visibile0);
   }
   if (rifScripto != nullptr)
   {
      for (int k = 0; k < 3; k++)
         m->rif[k] = rifScripto[k];
      m->origine = "script";
      PLOGI << "Export2D: R21O part '" << part->GetName() << "' moves in X/Y/Z (script): baked at " << m->rif[0] << ", " << m->rif[1] << ", " << m->rif[2]
            << " (pose in the .vpx " << m->riposo[0] << ", " << m->riposo[1] << ", " << m->riposo[2] << ')';
      return;
   }
   if (m->origine == "script")
      return;
   float r[3] = { m->riposo[0], m->riposo[1], m->riposo[2] };
   if (RifDelRegistro(part->GetName(), r))
   {
      for (int k = 0; k < 3; k++)
         m->rif[k] = r[k];
      m->origine = "registro";
   }
   else if (m->origine.empty())
      m->origine = "riposo del .vpx";
   PLOGI << "Export2D: R21O part '" << part->GetName() << "' moves in X/Y/Z (" << m->origine << "): baked at " << m->rif[0] << ", " << m->rif[1] << ", " << m->rif[2]
         << " (pose in the .vpx " << m->riposo[0] << ", " << m->riposo[1] << ", " << m->riposo[2] << ')';
}

// Script text, line by line, without comments, lower case: the names and properties written by it
static void FindScriptParts()
{
   s_scriptParts.clear();
   PinTable* const t = g_pplayer->m_ptable;
   std::map<string, std::set<string>> props; // lower case name -> "visible" / "isdropped" / "collidable"
   const string src = lowerCase(t->m_script_text.empty() ? DesignTable()->m_script_text : t->m_script_text);
   std::vector<std::pair<string, string>> loops; // For Each variable -> collection
   auto isWord = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
   // -----------------------------------------------------------------------------------------------------------------
   // R21O (08/12/2026): the script can reach a part through a VARIABLE. «For Each prim In SelectedPokemonPrimitives» with
   // «prim.Visible = True» / «prim.X = …», where the variable holds Array(part, part, …) or the return of a function that
   // builds such arrays (Pokemon: GetPokemonPrimitives), and «For Each prim In Array(A, B, C)» (the same script resets every
   // Pokemon that way). Only the TEXT of the script is read (nothing of it is run) and every name found is then looked up
   // among the real parts of the table, so a word that is not a part does nothing.
   // The ARRAYS of the script: «A = Array(…)», «A = F(…)», «A = B» and, for every Sub / Function, the arrays written inside
   // its body (the «Case» branches of a function that returns a different array for every name). The union of them all is
   // the set of parts a loop can walk through.
   std::vector<std::pair<string, string>> frasi; // (statement, the Sub / Function it belongs to)
   {
      string corpo;
      size_t pos2 = 0;
      while (pos2 < src.size())
      {
         size_t end = src.find('\n', pos2);
         if (end == string::npos)
            end = src.size();
         string line = src.substr(pos2, end - pos2);
         pos2 = end + 1;
         bool inText = false;
         for (size_t i = 0; i < line.size(); i++)
            if (line[i] == '"')
               inText = !inText;
            else if (line[i] == '\'' && !inText)
            {
               line.resize(i);
               break;
            }
         std::vector<string> parti;
         {
            string cur;
            inText = false;
            for (char c : line)
            {
               if (c == '"')
                  inText = !inText;
               if (c == ':' && !inText)
               {
                  parti.push_back(cur);
                  cur.clear();
               }
               else
                  cur += c;
            }
            parti.push_back(cur);
         }
         for (string st : parti)
         {
            const size_t a = st.find_first_not_of(" \t\r");
            if (a == string::npos)
               continue;
            st = st.substr(a);
            const size_t e = st.find_last_not_of(" \t\r");
            if (e != string::npos)
               st.resize(e + 1);
            const bool apre = st.rfind("sub ", 0) == 0 || st.rfind("function ", 0) == 0;
            frasi.push_back({ st, apre ? string() : corpo });
            if (apre)
            {
               string n = st.substr(st.find(' ') + 1);
               const size_t par = n.find('(');
               if (par != string::npos)
                  n.resize(par);
               corpo = n;
            }
            else if (st == "end sub" || st == "end function")
               corpo.clear();
         }
      }
   }
   std::map<string, std::set<string>> arrayDi, chiamaDi, aliasDi, arrayFun, aliasFun, chiamaFun;
   // the bare names inside «Array(…)»: no quotes, no numbers, no members (a.b)
   auto nomiArray = [&isWord](const string& rhs) -> std::set<string>
   {
      std::set<string> out;
      const size_t p1 = rhs.find('('), p2 = rhs.rfind(')');
      if (p1 == string::npos || p2 == string::npos || p2 <= p1 + 1)
         return out;
      const string dentro = rhs.substr(p1 + 1, p2 - p1 - 1);
      string cur;
      for (size_t i = 0; i <= dentro.size(); i++)
         if (i == dentro.size() || dentro[i] == ',')
         {
            const size_t b = cur.find_first_not_of(" \t");
            const size_t e = cur.find_last_not_of(" \t");
            if (b != string::npos)
            {
               const string nm = cur.substr(b, e - b + 1);
               if (!nm.empty() && std::all_of(nm.begin(), nm.end(), isWord) && !std::isdigit((unsigned char)nm[0]))
                  out.insert(nm);
            }
            cur.clear();
         }
         else
            cur += dentro[i];
      return out;
   };
   std::vector<std::pair<string, string>> cicli;              // For Each variable -> expression as written
   std::map<string, std::pair<std::array<float, 3>, int>> rifPerVar; // variable -> pose it is SHOWN at, and which axes
   {
      std::map<string, std::array<float, 3>> ultimo; // variable -> last X / Y / Z written in the body being read
      std::map<string, int> ultimoMask;
      string corpoPrec = "\x01";
      for (const auto& [st, corpo] : frasi)
      {
         if (corpo != corpoPrec)
         {
            ultimo.clear();
            ultimoMask.clear();
            corpoPrec = corpo;
         }
         // «nome.proprieta = valore»
         for (size_t d = st.find('.'); d != string::npos; d = st.find('.', d + 1))
         {
            size_t b = d;
            while (b > 0 && isWord(st[b - 1]))
               b--;
            if (b == d)
               continue;
            size_t e = d + 1;
            while (e < st.size() && isWord(st[e]))
               e++;
            if (e == d + 1)
               continue;
            size_t k = e;
            while (k < st.size() && (st[k] == ' ' || st[k] == '\t'))
               k++;
            if (k >= st.size() || st[k] != '=' || (k + 1 < st.size() && st[k + 1] == '='))
               continue;
            size_t vb = k + 1;
            while (vb < st.size() && (st[vb] == ' ' || st[vb] == '\t'))
               vb++;
            const size_t ve = st.find_last_not_of(" \t");
            if (ve == string::npos || ve < vb)
               continue;
            const string v = st.substr(vb, ve - vb + 1);
            const string nome = st.substr(b, d - b), prop = st.substr(d + 1, e - d - 1);
            // the reference pose: the last X / Y / Z of the variable before the very statement that SHOWS it
            if (prop == "x" || prop == "y" || prop == "z")
            {
               char* fine = nullptr;
               const float num = strtof(v.c_str(), &fine);
               if (fine != nullptr && *fine == 0)
               {
                  const int k2 = prop == "x" ? 0 : prop == "y" ? 1 : 2;
                  std::array<float, 3>& u = ultimo[nome];
                  if (!ultimoMask[nome])
                     u = { 0.f, 0.f, 0.f };
                  u[k2] = num;
                  ultimoMask[nome] |= 1 << k2;
               }
            }
            else if (prop == "visible" && (v == "true" || v == "1" || v == "-1") && ultimoMask[nome])
            {
               // of all the bodies, the HIGHEST Z wins: a part under the playfield is not visible at all, so the place it
               // is shown at is the highest one the script gives it (Pokemon: the platform, Z = 20, not the entry Z = −119)
               const std::array<float, 3>& u = ultimo[nome];
               const int mask = ultimoMask[nome];
               const auto it = rifPerVar.find(nome);
               if (it == rifPerVar.end())
                  rifPerVar.emplace(nome, std::make_pair(u, mask));
               else
               {
                  const bool zu = (mask & 4) != 0, zv = (it->second.second & 4) != 0;
                  if ((zu && !zv) || (zu && zv && u[2] > it->second.first[2]))
                     it->second = std::make_pair(u, mask);
               }
            }
         }
         // «A = Array(…)» / «A = F(…)» / «A = B»: the left side must be one name and nothing else (not «if x = 1»)
         size_t eq = string::npos;
         {
            bool inText = false;
            for (size_t i = 0; i < st.size(); i++)
               if (st[i] == '"')
                  inText = !inText;
               else if (st[i] == '=' && !inText && (i == 0 || st[i - 1] != '=') && (i + 1 >= st.size() || st[i + 1] != '='))
               {
                  eq = i;
                  break;
               }
         }
         if (eq != string::npos)
         {
            string sinistra = st.substr(0, eq);
            while (!sinistra.empty() && (sinistra.back() == ' ' || sinistra.back() == '\t'))
               sinistra.pop_back();
            size_t w = sinistra.size();
            while (w > 0 && isWord(sinistra[w - 1]))
               w--;
            const string lhs = sinistra.substr(w);
            const bool soloNome = w == 0;
            size_t vb = eq + 1;
            while (vb < st.size() && (st[vb] == ' ' || st[vb] == '\t'))
               vb++;
            string rhs = vb < st.size() ? st.substr(vb) : string();
            while (!rhs.empty() && (rhs.back() == ' ' || rhs.back() == '\t'))
               rhs.pop_back();
            if (soloNome && !lhs.empty() && !rhs.empty())
            {
               if (rhs.rfind("array(", 0) == 0)
               {
                  const std::set<string> nomi = nomiArray(rhs);
                  arrayDi[lhs].insert(nomi.begin(), nomi.end());
                  if (!corpo.empty())
                     arrayFun[corpo].insert(nomi.begin(), nomi.end());
               }
               else if (const size_t par = rhs.find('('); par != string::npos)
               {
                  const string f = rhs.substr(0, par);
                  if (std::all_of(f.begin(), f.end(), isWord))
                  {
                     chiamaDi[lhs].insert(f);
                     if (!corpo.empty())
                        chiamaFun[corpo].insert(f);
                  }
               }
               else if (std::all_of(rhs.begin(), rhs.end(), isWord))
               {
                  aliasDi[lhs].insert(rhs);
                  if (!corpo.empty())
                     aliasFun[corpo].insert(rhs);
               }
            }
         }
      }
      // the arrays travel: «A = B», «A = F(…)», «F = locale», «F = G(…)». Four passes are enough for any real script
      for (int giro = 0; giro < 4; giro++)
      {
         for (auto& [v, set] : arrayDi)
         {
            for (const string& a : aliasDi[v])
            {
               const auto ia = arrayDi.find(a);
               if (ia != arrayDi.end())
                  set.insert(ia->second.begin(), ia->second.end());
               const auto ic = chiamaDi.find(a);
               if (ic != chiamaDi.end())
                  for (const string& f : ic->second)
                  {
                     const auto itf = arrayFun.find(f);
                     if (itf != arrayFun.end())
                        set.insert(itf->second.begin(), itf->second.end());
                  }
            }
            for (const string& f : chiamaDi[v])
            {
               const auto itf = arrayFun.find(f);
               if (itf != arrayFun.end())
                  set.insert(itf->second.begin(), itf->second.end());
            }
         }
         for (auto& [f, set] : arrayFun)
         {
            for (const string& v : aliasFun[f])
            {
               const auto iv = arrayDi.find(v);
               if (iv != arrayDi.end())
                  set.insert(iv->second.begin(), iv->second.end());
               const auto ic = chiamaDi.find(v);
               if (ic != chiamaDi.end())
                  for (const string& g : ic->second)
                  {
                     const auto ig = arrayFun.find(g);
                     if (ig != arrayFun.end())
                        set.insert(ig->second.begin(), ig->second.end());
                  }
            }
            for (const string& g : chiamaFun[f])
            {
               const auto ig = arrayFun.find(g);
               if (ig != arrayFun.end())
                  set.insert(ig->second.begin(), ig->second.end());
            }
         }
      }
   }
   // the parts a «For Each … In expr» can walk through: an Array written there, a variable that holds one (directly, through
   // an alias or through a function), or the name of a function that builds them
   auto nomiDi = [&](const string& expr) -> std::set<string>
   {
      std::set<string> out;
      if (expr.empty())
         return out;
      if (expr.rfind("array(", 0) == 0)
         return nomiArray(expr);
      const size_t par = expr.find('(');
      const string base = par == string::npos ? expr : expr.substr(0, par);
      const auto ita = arrayDi.find(expr);
      if (ita != arrayDi.end())
         out.insert(ita->second.begin(), ita->second.end());
      std::set<string> funzioni { base };
      const auto itc = chiamaDi.find(expr);
      if (itc != chiamaDi.end())
         funzioni.insert(itc->second.begin(), itc->second.end());
      for (const string& f : funzioni)
      {
         const auto itf = arrayFun.find(f);
         if (itf != arrayFun.end())
            out.insert(itf->second.begin(), itf->second.end());
      }
      return out;
   };

   size_t pos = 0;
   while (pos < src.size())
   {
      size_t end = src.find('\n', pos);
      if (end == string::npos)
         end = src.size();
      string line = src.substr(pos, end - pos);
      pos = end + 1;
      bool inText = false;
      for (size_t i = 0; i < line.size(); i++)
      {
         if (line[i] == '"')
            inText = !inText;
         else if (line[i] == '\'' && !inText)
         {
            line.resize(i);
            break;
         }
      }
      // statements of the line (split on ':' outside texts)
      std::vector<string> parts;
      {
         string cur;
         inText = false;
         for (char c : line)
         {
            if (c == '"')
               inText = !inText;
            if (c == ':' && !inText)
            {
               parts.push_back(cur);
               cur.clear();
            }
            else
               cur += c;
         }
         parts.push_back(cur);
      }
      for (string st : parts)
      {
         const size_t a = st.find_first_not_of(" \t\r");
         if (a == string::npos)
            continue;
         st = st.substr(a);
         if (st.rfind("for each ", 0) == 0)
         {
            // R21O: «For Each v In expr» — v is the variable, expr the collection or the expression (an Array, a variable, a
            // function). The whole expression is kept for nomiDi(), the first word still names a collection of the table.
            string resto = st.substr(9);
            size_t b = resto.find_first_not_of(" \t");
            resto = b == string::npos ? string() : resto.substr(b);
            const size_t sp = resto.find_first_of(" \t");
            const string var = sp == string::npos ? resto : resto.substr(0, sp);
            string expr = sp == string::npos ? string() : resto.substr(sp);
            b = expr.find_first_not_of(" \t");
            expr = b == string::npos ? string() : expr.substr(b);
            if (expr.rfind("in", 0) == 0)
            {
               expr = expr.substr(2);
               b = expr.find_first_not_of(" \t");
               expr = b == string::npos ? string() : expr.substr(b);
            }
            string coll = expr;
            const size_t cs = coll.find_first_of(" \t(");
            if (cs != string::npos)
               coll.resize(cs);
            if (!var.empty() && !coll.empty())
            {
               loops.push_back({ var, coll });
               cicli.push_back({ var, expr });
            }
            continue;
         }
         // R21O: «For i = 1 To 124 … Next» is a plain counter loop: it has its own «Next» and must not close a «For Each»
         // (the pile of loops went out of step with it, so the properties written on a loop variable sometimes landed on the
         // loop and sometimes on the variable: on Pokemon the parts got only «z» and never «Visible»)
         if (st.rfind("for ", 0) == 0 && st.find(" each ") == string::npos && st.find('=') != string::npos)
         {
            loops.push_back({ string(), string() });
            continue;
         }
         if ((st == "next" || st.rfind("next ", 0) == 0 || st.rfind("next\r", 0) == 0) && !loops.empty())
         {
            loops.pop_back();
            continue;
         }
         // 2026-12-01: «FlashForMs NAME, …» blinks a light or shows / hides a flasher (the script builds the flasher
         // timer at run time, «Me.Visible»: its name is only in the call)
         if (st.rfind("flashforms ", 0) == 0)
         {
            std::istringstream is(st.substr(11));
            string nm;
            std::getline(is, nm, ',');
            nm.erase(std::remove_if(nm.begin(), nm.end(), [](char c) { return c == ' ' || c == '\t' || c == '\r'; }), nm.end());
            if (!nm.empty())
               props[nm].insert("visible");
         }
         // NAME.PROPERTY = (spaces allowed around the dot and the sign); «If … Then NAME.Visible = 1» too
         static const char* const PROPS[] = { "visible", "isdropped", "collidable", "rotx", "roty", "rotz", "transx", "transy", "transz",
            "objrotx", "objroty", "objrotz", "image", "imagea", "x", "y", "z" };
         for (const char* pr : PROPS)
         {
            const string key = string(".") + pr;
            for (size_t k = st.find(key); k != string::npos; k = st.find(key, k + 1))
            {
               size_t e = k + key.size();
               if (e < st.size() && isWord(st[e]))
                  continue;
               while (e < st.size() && (st[e] == ' ' || st[e] == '\t'))
                  e++;
               if (e >= st.size() || st[e] != '=' || (e + 1 < st.size() && st[e + 1] == '='))
                  continue;
               size_t b = k;
               while (b > 0 && (st[b - 1] == ' ' || st[b - 1] == '\t'))
                  b--;
               size_t w = b;
               while (w > 0 && isWord(st[w - 1]))
                  w--;
               if (w == b || (w > 0 && st[w - 1] == '.'))
                  continue; // no name, or a member of something else (a.b.Visible)
               const string name = st.substr(w, b - w);
               // image written by the script: keep the image NAME (a text in quotes) to bake the part with it
               if (string(pr) == "image" || string(pr) == "imagea")
               {
                  const size_t q1 = st.find('"', e + 1), q2 = q1 == string::npos ? string::npos : st.find('"', q1 + 1);
                  if (q2 != string::npos && q2 > q1 + 1)
                     props[name].insert(string(pr) + "=" + st.substr(q1 + 1, q2 - q1 - 1));
               }
               bool viaLoop = false;
               for (const auto& [var, coll] : loops)
                  if (!var.empty() && var == name)
                  {
                     props["@" + coll].insert(pr); // every part of the collection
                     viaLoop = true;
                  }
               // R21O: the property goes on the NAME too, always: a loop variable holds parts (an Array or a function of the
               // script), and the names found by the arrays are the ones the parts are matched with (see the merge below)
               props[name].insert(pr);
               (void)viaLoop;
            }
         }
      }
   }
   // R21O: every name a «For Each v In …» can walk through takes the properties written on v (Visible, X, Y, Z, RotX…), and
   // the pose where the script shows it. Only names that really are parts of the table survive the lookup below.
   std::map<string, std::pair<std::array<float, 3>, int>> rifNomi;
   for (const auto& [var, expr] : cicli)
   {
      const auto pr = props.find(var);
      if (pr == props.end())
         continue;
      const std::set<string> nomi = nomiDi(expr);
      for (const string& nome : nomi)
      {
         props[nome].insert(pr->second.begin(), pr->second.end());
         const auto itr = rifPerVar.find(var);
         if (itr == rifPerVar.end())
            continue;
         const auto itn = rifNomi.find(nome);
         if (itn == rifNomi.end())
            rifNomi.emplace(nome, itr->second);
         else
         {
            const bool zu = (itr->second.second & 4) != 0, zv = (itn->second.second & 4) != 0;
            if ((zu && !zv) || (zu && zv && itr->second.first[2] > itn->second.first[2]))
               itn->second = itr->second;
         }
      }
   }
   std::map<IEditable*, std::set<string>> byPart;
   for (IEditable* part : t->GetParts())
      if (const auto it = props.find(lowerCase(part->GetName())); it != props.end())
         byPart[part].insert(it->second.begin(), it->second.end());
   for (auto* coll : t->GetCollections())
      if (const auto it = props.find("@" + lowerCase(static_cast<IScriptable*>(coll)->get_Name())); it != props.end())
         for (IEditable* part : coll->GetParts())
            byPart[part].insert(it->second.begin(), it->second.end());
   // 2026-12-06: in the order of the table (the map is keyed by address, so its order changed at every export)
   PinTable* const design = DesignTable();
   for (IEditable* const part : t->GetParts())
   {
      const auto found = byPart.find(part);
      if (found == byPart.end())
         continue;
      const std::set<string>& pr = found->second;
      const ItemTypeEnum it = part->GetItemType();
      if (it == eItemLight || it == eItemFlipper || it == eItemSpinner || it == eItemGate || it == eItemBumper || it == eItemHitTarget
         || it == eItemPlunger || it == eItemBall || it == eItemTimer || it == eItemTextbox || it == eItemDispReel || it == eItemLightSeq)
         // R16T, 2026-12-06: flashers are script parts again (they were excluded in R16J and the 9 flashers the MIB script
         // shows / hides disappeared from the package). The double drawing R16J was chasing is fixed in Play2D, which does
         // not draw a flasher live when a baked part of the script with the same name exists.
         continue;
      ScriptPart sp { part };
      sp.visible = pr.count("visible") != 0;
      sp.dropped = pr.count("isdropped") != 0;
      sp.collidable = pr.count("collidable") != 0;
      GetBoolProp(part, L"Visible", sp.startVisible);
      GetBoolProp(part, L"IsDropped", sp.startDropped);
      GetBoolProp(part, L"Collidable", sp.startCollidable);
      for (const char* mp : MOVE_PROPS)
         if (pr.count(mp))
         {
            sp.moved.push_back(mp);
            // 2026-12-06: the value written in the table (a script timer can be moving the part while exporting)
            {
               IEditable* const dp = design && design != t ? design->GetElementByName(part->GetName().c_str()) : nullptr;
               sp.startMoved[mp] = GetFloatProp(dp ? dp : part, mp);
            }
            if ((string(mp) == "rotx" || string(mp) == "roty") && sp.spinProp.empty())
               sp.spinProp = mp;
         }
      for (const string& x : pr)
         for (const char* ip : { "image=", "imagea=" })
            if (x.rfind(ip, 0) == 0)
            {
               sp.imageProp = string(ip) == "image=" ? "Image"s : "ImageA"s;
               const string im = x.substr(strlen(ip));
               if (std::find(sp.images.begin(), sp.images.end(), im) == sp.images.end())
                  sp.images.push_back(im);
            }
      if (!sp.imageProp.empty())
         sp.startImage = GetStringProp(part, sp.imageProp);
      if (sp.visible || sp.dropped || !sp.moved.empty() || !sp.images.empty())
      {
         // R21O: a part the script moves in X / Y / Z is baked at a REFERENCE POSE (see ParteMobile): the script text when it
         // writes the position where it shows the part, the game registry otherwise, the pose of the .vpx as the last resort
         if (pr.count("x") || pr.count("y") || pr.count("z"))
         {
            const auto itr = rifNomi.find(lowerCase(part->GetName()));
            if (itr != rifNomi.end() && (itr->second.second & 4) != 0)
            {
               float r[3];
               for (int k = 0; k < 3; k++)
                  r[k] = (itr->second.second & (1 << k)) ? itr->second.first[k] : GetFloatProp(part, ASSI[k]);
               AggiungiMobile(part, r);
            }
            else
               AggiungiMobile(part, nullptr);
         }
      }
      else if (!sp.collidable)
         continue;
      s_scriptParts.push_back(sp);
   }
   PLOGI << "Export2D: " << s_scriptParts.size() << " parts changed by the table script (Visible / IsDropped / Collidable)";
}

static const ScriptPart* ScriptPartOf(const IEditable* part)
{
   for (const ScriptPart& sp : s_scriptParts)
      if (sp.part == part)
         return &sp;
   return nullptr;
}

// A part of the script is drawn in a state: 1 = shown (visible, raised), 0 = hidden (invisible or dropped)
static void SetScriptState(const ScriptPart& sp, bool shown)
{
   if (sp.visible)
      SetBoolProp(sp.part, L"Visible", shown);
   if (sp.dropped)
      SetBoolProp(sp.part, L"IsDropped", !shown);
}

// Data to animate a baked trigger (play2d.json "animazione", 2026-12-02): shape, position, VPX animation limit and speed
static nlohmann::json TriggerAnimation(const Trigger* const tr)
{
   static const char* const SHAPES[] = { "None", "WireA", "Star", "WireB", "Button", "WireC", "WireD", "Inder" };
   return { { "forma", SHAPES[std::clamp((int)tr->m_d.m_shape, 0, 7)] }, { "centro", { tr->m_d.m_vCenter.x, tr->m_d.m_vCenter.y } }, { "raggio", tr->m_d.m_radius },
      { "rotazione_gradi", tr->m_d.m_rotation }, { "altezza_urto", tr->m_d.m_hit_height }, { "spessore_filo", tr->m_d.m_wireThickness }, { "limite", tr->GetAnimLimit() },
      { "velocita", tr->m_d.m_animSpeed }, { "superficie", tr->m_d.m_szSurface } };
}

// Flashers the table script changes (R16J, 2026-12-06): image A or B, position (X, Y), Height, rotation (RotX/RotY/RotZ)
// or colour written by the script. Such a flasher cannot be baked as one image (it would keep the same picture in every
// state): it stays drawn live by the 2D game, exactly as before. Visible and intensity do NOT make it dynamic: the baked
// image is simply scaled by the current opacity (0 when the flasher is off). The script is only read, never run.
static void FindFlasherDynamics()
{
   if (s_flaPropsRead)
      return;
   s_flaPropsRead = true;
   s_flaProps.clear();
   const string src = lowerCase(g_pplayer->m_ptable->m_script_text.empty() ? DesignTable()->m_script_text : g_pplayer->m_ptable->m_script_text);
   auto isWord = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
   static const char* const PROPS[] = { "imagea", "imageb", "x", "y", "height", "rotx", "roty", "rotz", "color" };
   size_t pos = 0;
   while (pos < src.size())
   {
      size_t end = src.find('\n', pos);
      if (end == string::npos)
         end = src.size();
      string line = src.substr(pos, end - pos);
      pos = end + 1;
      bool inText = false;
      for (size_t i = 0; i < line.size(); i++)
         if (line[i] == '"')
            inText = !inText;
         else if (line[i] == '\'' && !inText)
         {
            line.resize(i); // comment
            break;
         }
      for (const char* pr : PROPS)
      {
         const string key = string(".") + pr;
         for (size_t k = line.find(key); k != string::npos; k = line.find(key, k + 1))
         {
            size_t e = k + key.size();
            if (e < line.size() && isWord(line[e]))
               continue; // .xy, .rotxy...
            while (e < line.size() && (line[e] == ' ' || line[e] == '\t' || line[e] == '\r'))
               e++;
            if (e >= line.size() || line[e] != '=' || (e + 1 < line.size() && line[e + 1] == '='))
               continue;
            size_t b = k;
            while (b > 0 && (line[b - 1] == ' ' || line[b - 1] == '\t'))
               b--;
            size_t w = b;
            while (w > 0 && isWord(line[w - 1]))
               w--;
            if (w == b || (w > 0 && line[w - 1] == '.'))
               continue; // no name, or a member of something else
            s_flaProps[line.substr(w, b - w)].insert(pr);
         }
      }
   }
}

// R18B (07/12/2026 night): the poses of a plunger are the positions its tip REALLY takes, not the whole geometric stroke.
// The physics moves PlungerMoverObject::m_pos between m_frameEnd (the forward end of the stroke, reached when the spring
// bounces off the barrel spring after the release) and m_frameStart (fully pulled: the clamp of UpdateVelocities), and it
// rests at m_frameEnd + parkPosition*m_frameLen (HitPlunger builds m_pos there, hitplunger.cpp). The old bake sampled
// m_frameStart..m_frameEnd with 9 fixed steps: the rest position fell between two images (so the closest pose the game took
// was off by half a step) and the outer half step was a position the plunger only crosses for a few milliseconds. Here the
// rest position is a pose of its own, exactly as the engine computes it, and the poses leave it in both directions with a
// step short enough that the tip moves at most PLUNGER_MAX_TIP_STEP_PX pixels in the baked picture. The game takes the
// closest pose (Play2D.cpp, PartState), so half a step is all the error it can make and no interpolation is invented.
static constexpr float PLUNGER_MAX_TIP_STEP_PX = 2.f; // most the tip may move between two neighbouring poses, baked pixels

static std::vector<float> PlungerPoses(const Plunger& pl, const PlungerMoverObject& pm)
{
   const float lo = std::min(pm.m_frameEnd, pm.m_frameStart), hi = std::max(pm.m_frameEnd, pm.m_frameStart);
   // Rest position exactly as the engine builds it: parkPosition is a property of each plunger, never assumed (hitplunger.cpp)
   const float rest = std::clamp(pm.m_frameEnd + pm.m_restPos * pm.m_frameLen, lo, hi);
   std::vector<float> v { rest };
   if (hi - lo < 1e-3f)
      return v; // no stroke: the plunger cannot move, one image is enough
   // How many baked pixels the tip moves per VPU. The tip is drawn at y = m_pos (Plunger::Render picks the mesh frame from
   // m_pos and the mesh runs from m_d.m_v.y at m_frameStart to m_d.m_v.y - stroke at m_frameEnd), so the two ends of the
   // travel are projected with the camera of THIS bake: the step comes out of the real picture, for every table, view and
   // resolution, instead of being a fixed number that is right only for one of them.
   const float x = pl.m_d.m_v.x;
   const float z = g_pplayer->m_ptable->GetSurfaceHeight(pl.m_d.m_szSurface, x, pl.m_d.m_v.y) + pl.m_d.m_zAdjust;
   double ax, ay, bx, by;
   FotoPixel(Vertex3Ds(x, lo, z), ax, ay);
   FotoPixel(Vertex3Ds(x, hi, z), bx, by);
   const double pixels = std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by));
   const float step = pixels > (double)PLUNGER_MAX_TIP_STEP_PX ? (hi - lo) * (float)((double)PLUNGER_MAX_TIP_STEP_PX / pixels) : (hi - lo);
   // Two runs of poses: rest -> pulled and rest -> forward end. Inside a run the intervals are equal and no longer than the
   // step (the last one may be shorter), so no two neighbouring poses are further apart than the allowed pixels.
   const auto run = [&v, step](const float from, const float to)
   {
      const float d = fabsf(to - from);
      if (d < 1e-3f)
         return;
      const int n = std::max(1, (int)std::ceil(d / step));
      for (int k = 1; k < n; k++)
         v.push_back(from + (to - from) * (float)k / (float)n);
      v.push_back(to);
   };
   run(rest, hi);
   run(rest, lo);
   PLOGI << "Export2D: plunger '" << pl.GetName() << "': " << v.size() << " poses, rest " << rest << " VPU (park position " << pm.m_restPos << "), travel " << lo << " (forward end) .. " << hi
         << " (pulled), tip travel " << pixels << " baked pixels, step " << step << " VPU (" << (float)(pixels * (double)(step / (hi - lo))) << " pixels)";
   return v;
}

// R18D (07/12/2026): the poses of a bumper. The ring and the skirt are BOTH part of the state VPX animates on a hit
// (Bumper::UpdateAnimation: the ring goes from 0 to -limit and back at ringSpeed, limit = ringDropOffset + heightScale/2,
// ~130 ms; the skirt leans by 5 degrees towards the point where the ball touched it and holds 160 ms, Bumper::UpdateSkirt),
// and until R18D the bake set the ring only, at three fixed levels, so the 2D game invented a squeeze, a flash and a glow
// to show a hit. Here the poses are the ring levels CROSSED with the skirt inclinations, and both counts come from a
// measurement on THIS table and THIS camera, never from a name (D-029).
struct BumperPose
{
   float ring;                   // m_bumperanim_ringAnimOffset (VPU, 0 = ring up)
   bool tilted = false;          // the skirt leans towards (hitX, hitY)
   float hitX = 0.f, hitY = 0.f; // hit position, offset from the centre (VPU): UpdateSkirt only uses its ANGLE
   float rotx = 0.f, roty = 0.f; // the tilt VPX produced for it, read back from the bumper (degrees)
};

static constexpr float BUMPER_MAX_STEP_PX = 2.f; // most a point of the picture may move between two neighbouring ring poses

static std::vector<BumperPose> BumperPoses(Bumper& b)
{
   const BumperData& d = b.m_d;
   const float limit = d.m_ringDropOffset + d.m_heightScale * 0.5f; // exactly the limit of Bumper::UpdateAnimation
   const float base = g_pplayer->m_ptable->GetSurfaceHeight(d.m_szSurface, d.m_vCenter.x, d.m_vCenter.y);
   // Ring levels. How many are needed is measured on the picture: the bottom rim of the ring mesh (radius 1.2451 * radius,
   // z = -0.122016 * heightScale) is projected with the camera of THIS bake at the two ends of the travel, and the number
   // of intervals follows so that no point moves more than BUMPER_MAX_STEP_PX. Two intervals (0, -limit/2, -limit) are the
   // floor: those are the three poses the bake has always had, and on a nearly orthographic view from above (MIB: the whole
   // travel moves the picture by 0.07 px, so the ring shows itself by occlusion and not by movement) fewer would make the
   // ring step visibly. The same measure as the plunger's tip in R18B, valid for every table, view and resolution.
   int intervals = 2;
   float travel = 0.f;
   if (limit > 1e-3f)
   {
      const float rimR = 1.2451f * d.m_radius, rimZ = base + d.m_heightScale * -0.122016f;
      double ax, ay, bx, by;
      FotoPixel(Vertex3Ds(d.m_vCenter.x + rimR, d.m_vCenter.y, rimZ), ax, ay);
      FotoPixel(Vertex3Ds(d.m_vCenter.x + rimR, d.m_vCenter.y, rimZ - limit), bx, by);
      travel = (float)std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by));
      intervals = std::clamp((int)std::ceil(travel / BUMPER_MAX_STEP_PX), 2, 16);
   }
   // Skirt inclinations. VPX always leans the skirt by the SAME 5 degrees (SKIRT_TILT in Bumper::UpdateSkirt) and only the
   // direction of the lean follows the ball, so the poses are the directions of that lean: twelve of them 30 degrees apart
   // plus the straight skirt. Seen from above the lean is not a movement of the picture either: it is a border that turns
   // around the skirt (one side sinks into the base, the other lifts), so the step that matters is the ANGLE, and 30 degrees
   // keeps the 2D game within half a step of the real direction of any hit.
   constexpr int DIRECTIONS = 12;
   int dirs = d.m_skirtVisible ? DIRECTIONS : 0;
   // TEST SWITCH, off by default (VPX_EXPORT2D_BUMPER_LIVELLI / VPX_EXPORT2D_BUMPER_DIREZIONI, R18D): the list of the ring
   // levels and of the directions to bake, so that a photo of the animation at chosen milliseconds can be made of the very
   // states VPX has at those instants (the poses of the package itself are the measured grid above, and they stay so).
   std::vector<float> levelsTest;
   int dirsTest = -1;
   if (const char* const v = std::getenv("VPX_EXPORT2D_BUMPER_LIVELLI"); v && *v)
   {
      std::stringstream ss(v);
      string tok;
      while (std::getline(ss, tok, ','))
         if (!tok.empty())
            levelsTest.push_back((float)atof(tok.c_str()));
   }
   if (const char* const v = std::getenv("VPX_EXPORT2D_BUMPER_DIREZIONI"); v && *v)
      dirsTest = atoi(v);
   std::vector<BumperPose> poses;
   std::vector<float> levels;
   for (int k = 0; k <= intervals; k++)
      levels.push_back(-limit * (float)k / (float)intervals);
   if (!levelsTest.empty())
   {
      levels = levelsTest; // TEST SWITCH: the levels the caller asked for, as they are
      dirs = std::max(0, dirsTest);
      PLOGI << "Export2D: bumper '" << b.GetName() << "' TEST SWITCH: " << levels.size() << " levels, " << dirs << " directions";
   }
   for (int s = 0; s <= dirs; s++)
      for (const float r : levels)
      {
         BumperPose p { r };
         if (s > 0)
         {
            // A point one radius away in the wanted direction: UpdateSkirt turns the ANGLE of the hit position into m_rotx /
            // m_roty, so the distance of the point does not matter, only its direction. The angles are then read back from the
            // bumper: they are the ones the bake (and the game) will use.
            const float a = (float)(2.0 * M_PI) * (float)(s - 1) / (float)dirs;
            p.tilted = true;
            p.hitX = sinf(a) * d.m_radius;
            p.hitY = -cosf(a) * d.m_radius;
            b.SetSkirtHitForExport2D(d.m_vCenter.x + p.hitX, d.m_vCenter.y + p.hitY);
            p.rotx = b.GetSkirtRotXForExport2D();
            p.roty = b.GetSkirtRotYForExport2D();
         }
         poses.push_back(p);
      }
   b.SetSkirtStraightForExport2D(); // the table is left exactly as it was found
   // VPX holds the skirt for 160 ms and the ring runs all its levels in ~130 ms (Bumper::UpdateAnimation), so the two are
   // shown together: every ring level is baked with the straight skirt and with each direction (no combination is spared,
   // the 2D game can find the ring anywhere while the skirt leans).
   PLOGI << "Export2D: bumper '" << b.GetName() << "': " << poses.size() << " poses, ring 0 .. " << -limit << " in " << intervals
         << " intervals (travel " << travel << " baked pixels, step " << (intervals > 0 ? limit / (float)intervals : limit) << " VPU), skirt "
         << (dirs > 0 ? std::to_string(dirs) + " directions + straight" : "not visible (ring only)"s);
   return poses;
}

// ---------------------------------------------------------------------------------------------------------------------
// R18H (07/12/2026): poses from the GAME REGISTRY (registro_gioco.json, renderer/RegistroGioco.cpp, written by the step
// VPX_EXPORT2D_PASSO=registra of R18G). Until R18G the bake guessed from the TEXT of the script which parts move; the
// registry holds instead the fields that REALLY changed while the game ran, each with the interval it was seen taking.
// For the NUMERIC fields that change the shape or the place of a part and that the bake did not follow at all (heights and
// widths of ramps and surfaces, rotations and translations of the primitives, rotations of the flashers) the bake now makes
// one pose per value of the interval, with the count MEASURED in baked pixels (REGISTRO_MAX_STEP_PX: no point of the part
// moves more than that between two neighbouring poses, the same measure of the plunger in R18B and of the ring in R18D).
// A turn that never stops (interval wider than a whole turn) is covered by a whole turn, twelve poses at least (the number
// the bake always used for a part the script turns), read with the distance on the circle as the spinners.
// Decisions, for every table (no table name and no part name here):
//  - the values are applied through the very properties the script writes (IDispatch), so the engine itself regenerates
//    what depends on them (put_HeightBottom of a ramp, put_RotZ of a primitive and of a flasher);
//  - a part that has a field of the registry AND the guessed turn of the script text ('script_rot') keeps only the measured
//    poses of the registry;
//  - the cap of poses for one part is REGISTRO_MAX_POSE_PEZZO, all its fields together (a part with many fields gets a
//    smaller grid): the product of the poses of its fields is reduced, halving the field with the most poses, and the log
//    says what was reduced and why;
//  - a table without a registry is baked exactly as before: the registry is read only if the file is there.
static constexpr float REGISTRO_MAX_STEP_PX = 2.f; // most a point of the part may move between two neighbouring poses
static constexpr int REGISTRO_MAX_POSE_PEZZO = 48; // declared cap of poses of one part (all its fields together)

struct RegistroCampo
{
   IEditable* part = nullptr;
   string nome;                  // as the registry writes it: HeightBottom, RotY, Script.rotz
   string prop;                  // property read and written: the same name without "Script."
   string tipo;                  // part type of the registry (rampa, superficie, primitiva, flasher)
   float vmin = 0.f, vmax = 0.f; // interval seen during play
   float riposo = 0.f;           // value of the part in the .vpx: the pose every other image is baked with
   int cambi = 0;                // how many times it changed (order of importance)
   bool angolo = false;          // a turn that never stops: the interval is wider than a whole turn
   int pose = 0;                 // poses of this field (a line of values = the value of every pose)
};
struct RegistroParte
{
   IEditable* part = nullptr;
   std::vector<RegistroCampo*> campi;      // fields of this part the registry saw changing
   std::vector<std::vector<float>> valori; // one value per field for each pose
};
static std::vector<RegistroCampo> s_registroCampi;
static std::vector<RegistroParte> s_registroParti;
static bool s_registroLetto = false;

// R20D (07/12/2026): what the game registry saw on the LIGHTS. A light whose script gives it more than one colour is baked
// once per colour pair (Color / ColorFull): the 2D game then picks the image of the colour the light has now instead of
// always drawing the colour of the moment of the bake. A light whose X or Y moved by more than one table unit is MOVING:
// it is baked where it stands in the .vpx and the 2D game translates the image to the live position, so the halo follows
// the ball (rif = the centre and the halo height used in the bake). Nothing here names a table or a part.
struct LuceRegistro
{
   Light* part = nullptr;
   std::vector<std::pair<int, int>> coppie; // (Color, ColorFull) seen together; second = -1 when the registry has no ColorFull
   bool mobile = false;
   float xmin = 0.f, xmax = 0.f, ymin = 0.f, ymax = 0.f; // run of X / Y the registry saw (to say if it stays in the shape)
   float fmin = 0.f, fmax = 0.f;                         // run of the falloff the registry saw
   float rifX = 0.f, rifY = 0.f, rifZ = 0.f;             // where the light stands in the .vpx when the bake starts
   float falloff = 0.f;                                  // falloff used for the bake (the one of the .vpx, never forced)
};
static std::map<string, LuceRegistro> s_luciRegistro;                     // part name -> what the registry saw
static std::map<Light*, std::pair<COLORREF, COLORREF>> s_luciColori0;     // colours of every light before the jobs force them
static float s_luceCotta = -1.f;                                          // intensity really used by the light job being captured

// Which numeric field the bake can follow with poses, for the type of part the registry wrote: no other field is taken
// (images, Enabled, colours, the ball, the engine state that already has its own poses stay as they are).
static bool CampoDelRegistro(const string& tipo, const string& campo, string& prop, bool& rotazione)
{
   string c = campo;
   if (c.rfind("Script.", 0) == 0)
      c = c.substr(7); // route B of the registry: the same property, read through the script interface
   const string basso = lowerCase(c);
   rotazione = false;
   if (tipo == "rampa" || tipo == "superficie")
   {
      static const char* const ALT[] = { "heightbottom", "heighttop", "widthbottom", "widthtop", "leftwallheight", "rightwallheight" };
      for (const char* const a : ALT)
         if (basso == a)
         {
            prop = c;
            return true;
         }
      return false;
   }
   if (tipo == "primitiva")
   {
      static const char* const MOV[] = { "rotx", "roty", "rotz", "transx", "transy", "transz", "objrotx", "objroty", "objrotz" };
      for (const char* const m : MOV)
         if (basso == m)
         {
            prop = c;
            rotazione = basso.rfind("rot", 0) == 0 || basso.rfind("objrot", 0) == 0;
            return true;
         }
      return false;
   }
   if (tipo == "flasher")
   {
      if (basso == "rotx" || basso == "roty" || basso == "rotz")
      {
         prop = c;
         rotazione = true;
         return true;
      }
      return false;
   }
   return false;
}

// A set of points of the part as it is drawn now, in table units, enough to know how far its picture moves when one of its
// fields changes. It is the shape the renderer sees: the path of a ramp at its real heights, the outline of a surface, the
// box of a primitive with its rotations, the four corners of a flasher.
static void VerticiPezzo(IEditable* part, std::vector<Vertex3Ds>& out)
{
   out.clear();
   switch (part->GetItemType())
   {
   case eItemRamp:
   {
      Ramp* const r = static_cast<Ramp*>(part);
      const std::vector<std::unique_ptr<DragPoint>>& pts = r->m_curve.GetPoints();
      if (pts.size() < 2)
         break;
      std::vector<double> cum(pts.size(), 0.0);
      double tot = 0.0;
      for (size_t i = 1; i < pts.size(); i++)
      {
         const double dx = (double)pts[i]->GetX() - pts[i - 1]->GetX(), dy = (double)pts[i]->GetY() - pts[i - 1]->GetY();
         tot += sqrt(dx * dx + dy * dy);
         cum[i] = tot;
      }
      // the height of the path as Ramp::BuildVertexBuffer makes it: point z + share of the way * (top - bottom) + bottom
      for (size_t i = 0; i < pts.size(); i++)
      {
         const double t = tot > 1e-6 ? cum[i] / tot : 0.0;
         out.emplace_back(pts[i]->GetX(), pts[i]->GetY(),
            (float)((double)pts[i]->GetZ() + t * ((double)r->m_d.m_heighttop - (double)r->m_d.m_heightbottom) + (double)r->m_d.m_heightbottom));
      }
      break;
   }
   case eItemSurface:
   {
      // the outline of the surface as the engine reports it (the same call the editor uses), at the height it is drawn
      static_cast<Surface*>(part)->GetBoundingVertices(out, nullptr);
      break;
   }
   case eItemPrimitive:
   {
      Primitive* const pr = static_cast<Primitive*>(part);
      const Matrix3D& m = pr->RecalculateMatrices(); // scale * rotation * translation, as the renderer uses it
      // R21K (08/12/2026): a primitive WITH A 3D MESH is the mesh, not the nominal unit cube: the cube says nothing about
      // what is really drawn (on Pokemon CEB's mesh is 0.12 units while CEW's is 0.15: the pictures would be measured on
      // shapes of the wrong size, so the travel of a pose was not the travel on screen). The 8 corners of the mesh box
      // through the same matrix the renderer uses, exactly as Primitive::GetBoundingVertices does, but WITHOUT its
      // «not visible» early exit (here the shape is needed also while the part is hidden).
      if (pr->m_d.m_use3DMesh)
      {
         pr->m_mesh.UpdateBounds();
         if (pr->m_mesh.m_minAABound.x != FLT_MAX)
         {
            const Vertex3Ds& a = pr->m_mesh.m_minAABound, &b = pr->m_mesh.m_maxAABound;
            for (int i = 0; i < 8; i++)
            {
               Vertex3Ds p((i & 1) ? b.x : a.x, (i & 2) ? b.y : a.y, (i & 4) ? b.z : a.z);
               out.push_back(m.MultiplyVectorNoPerspective(p));
            }
            break;
         }
      }
      static const float BOX[8][3] = { { -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { -0.5f, 0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f },
         { -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f } };
      for (const auto& b : BOX)
      {
         Vertex3Ds p(b[0], b[1], b[2]);
         m.MultiplyVector(p);
         out.push_back(p);
      }
      break;
   }
   case eItemFlasher:
   {
      Vertex3D_NoTex2 q[4];
      if (static_cast<Flasher*>(part)->GetPlay2DQuad(q))
         for (const auto& v : q)
            out.emplace_back(v.x, v.y, v.z);
      break;
   }
   default: break;
   }
}

// How far a point of the part moves on the baked picture between two values of a field
static float PassoPixel(const Vertex3Ds& a, const Vertex3Ds& b)
{
   double ax, ay, bx, by;
   FotoPixel(a, ax, ay);
   FotoPixel(b, bx, by);
   const double dx = ax - bx, dy = ay - by;
   return (float)sqrt(dx * dx + dy * dy);
}

// Number of poses of one field, measured on the picture of the bake: the ends of the interval are applied to the part and
// the points of its shape are projected with the camera of the bake; no point may move more than REGISTRO_MAX_STEP_PX
// between two neighbouring poses. A turn that never stops (interval wider than a whole turn) is measured between two
// NEIGHBOURING poses (never 0 and 360, which are the same picture) at 30, 20 and 10 degrees of step: the first step that
// keeps every point of the shape within REGISTRO_MAX_STEP_PX wins (the farthest point from the centre of rotation is the one
// that moves most, so it is enough to take the largest movement of the shape).
static int PosePerCampo(RegistroCampo& c)
{
   int pose = 3;
   float travel = 0.f;
   if (c.angolo)
   {
      const float base = c.vmin;
      int passo = 0;
      for (const int gradi : { 30, 20, 10 })
      {
         std::vector<Vertex3Ds> v0, v1;
         SetFloatProp(c.part, c.prop, base);
         VerticiPezzo(c.part, v0);
         SetFloatProp(c.part, c.prop, base + (float)gradi);
         VerticiPezzo(c.part, v1);
         travel = 0.f;
         if (!v0.empty() && v0.size() == v1.size())
            for (size_t i = 0; i < v0.size(); i++)
               travel = std::max(travel, PassoPixel(v0[i], v1[i]));
         if (travel <= REGISTRO_MAX_STEP_PX)
         {
            passo = gradi;
            break;
         }
         PLOGI << "Export2D: registry '" << c.part->GetName() << "' field " << c.nome << ": " << gradi << " degrees of step move the shape "
               << travel << " baked pixels, too much";
      }
      // even 10 degrees is over the limit: the declared cap of the part is the limit (the step becomes 360 / cap)
      pose = passo > 0 ? std::max(12, 360 / passo) : REGISTRO_MAX_POSE_PEZZO;
      SetFloatProp(c.part, c.prop, c.riposo);
      PLOGI << "Export2D: registry '" << c.part->GetName() << "' field " << c.nome << ": " << c.vmin << " .. " << c.vmax << " (" << c.cambi
            << " changes, turn) " << (passo > 0 ? std::to_string(passo) + " degrees of step, " + std::to_string(travel) + " px" : "even 10 degrees is too much"s)
            << " -> " << pose << " poses";
      return pose;
   }
   const float a = c.vmin, b = c.vmax;
   std::vector<Vertex3Ds> v0, v1;
   SetFloatProp(c.part, c.prop, a);
   VerticiPezzo(c.part, v0);
   SetFloatProp(c.part, c.prop, b);
   VerticiPezzo(c.part, v1);
   SetFloatProp(c.part, c.prop, c.riposo);
   if (!v0.empty() && v0.size() == v1.size())
   {
      for (size_t i = 0; i < v0.size(); i++)
         travel = std::max(travel, PassoPixel(v0[i], v1[i]));
      const int passi = std::max(1, (int)std::ceil(travel / REGISTRO_MAX_STEP_PX));
      pose = std::clamp(passi + 1, 3, REGISTRO_MAX_POSE_PEZZO); // passi intervals -> passi + 1 poses
   }
   PLOGI << "Export2D: registry '" << c.part->GetName() << "' field " << c.nome << ": " << c.vmin << " .. " << c.vmax
         << " (" << c.cambi << " changes, interval) travels " << travel << " baked pixels -> " << pose << " poses";
   return pose;
}

// The registry, read once: for every part and field it saw changing, the interval and the value the part has in the .vpx
static void LeggiRegistro()
{
   if (s_registroLetto)
      return;
   s_registroLetto = true;
   s_registroCampi.clear();
   const std::filesystem::path p = s_folder / "registro_gioco.json";
   std::error_code ec;
   if (!std::filesystem::exists(p, ec))
   {
      PLOGI << "Export2D: no game registry in " << PathToUTF8(s_folder) << ": the numeric fields are baked as before (one pose)";
      return;
   }
   nlohmann::json j;
   try
   {
      std::ifstream f(p);
      f >> j;
   }
   catch (const std::exception& e)
   {
      PLOGE << "Export2D: game registry not readable (" << e.what() << "): no poses from it";
      return;
   }
   if (!j.contains("riepilogo") || !j["riepilogo"].is_object())
      return;
   // The two routes of the registry can hold the same field twice (HeightBottom and Script.heightbottom, RotY and
   // Script.roty): the direct one is kept, the script one is dropped (as strumenti/confronta_registro.py does).
   std::map<string, std::set<string>> diretti; // part -> fields read without "Script."
   for (auto it = j["riepilogo"].begin(); it != j["riepilogo"].end(); ++it)
   {
      const string chiave = it.key();
      const size_t bar = chiave.find('|');
      if (bar == string::npos)
         continue;
      const string campo = chiave.substr(bar + 1);
      if (campo.rfind("Script.", 0) != 0)
         diretti[chiave.substr(0, bar)].insert(lowerCase(campo));
   }
   for (auto it = j["riepilogo"].begin(); it != j["riepilogo"].end(); ++it)
   {
      const string chiave = it.key();
      const size_t bar = chiave.find('|');
      if (bar == string::npos || !it.value().is_object())
         continue;
      const string pezzo = chiave.substr(0, bar), campo = chiave.substr(bar + 1);
      const nlohmann::json& r = it.value();
      if (!r.contains("min") || !r.contains("max"))
         continue; // a field with values and no numbers (an image name): not this step
      const string tipo = r.value("tipo", ""s);
      string prop;
      bool rotazione = false;
      if (!CampoDelRegistro(tipo, campo, prop, rotazione))
         continue;
      const string basso = lowerCase(prop);
      if (campo.rfind("Script.", 0) == 0 && diretti[pezzo].count(basso))
         continue; // already taken by the direct route
      IEditable* part = nullptr;
      for (IEditable* q : g_pplayer->m_ptable->GetParts())
         if (q->GetName() == pezzo)
         {
            part = q;
            break;
         }
      if (!part)
         continue;
      // R21O (08/12/2026): a primitive the game registry saw MOVING in X / Y / Z (the primitive properties X, Y, Z: the
      // Pokemon coming out of the elevator). It is NOT baked as one pose per value — the run of Z alone is −119 → 20 two
      // units at a time, more poses than the declared cap, times 139 parts — it is baked once at its reference pose and the
      // 2D game translates the image (see ParteMobile). The field still counts only if it really changed: every primitive
      // has X / Y / Z in the registry, also the ones that never move (n = 1, run 0).
      if (tipo == "primitiva")
      {
         string campo2 = campo;
         if (campo2.rfind("Script.", 0) == 0)
            campo2 = campo2.substr(7);
         const string basso2 = lowerCase(campo2);
         if (basso2 == "x" || basso2 == "y" || basso2 == "z")
         {
            if (r.value("max", 0.f) - r.value("min", 0.f) > 0.5f || r.value("min", 0.f) - r.value("max", 0.f) > 0.5f)
               AggiungiMobile(part, nullptr);
            continue;
         }
      }
      RegistroCampo c;
      c.part = part;
      c.nome = campo;
      c.prop = prop;
      c.tipo = tipo;
      c.vmin = r.value("min", 0.f);
      c.vmax = r.value("max", 0.f);
      c.cambi = r.value("n", 0);
      c.riposo = GetFloatProp(part, prop, c.vmin);
      c.angolo = rotazione && c.vmax - c.vmin > 360.f;
      if (!c.angolo && fabsf(c.vmax - c.vmin) < 1e-4f)
         continue; // the field changed but came back to the same value: nothing to follow
      s_registroCampi.push_back(c);
   }
   // R20D (07/12/2026): the LIGHTS. <luce>|Colori holds the colour pairs the script left on the light ("color/colorfull",
   // the state after every colour event), <luce>|X and <luce>|Y the run of its position: more than one table unit of run
   // means the script MOVES the light. Only the entries whose tipo is «luce» are read, and a field of the script route
   // («Script.…») is dropped: the direct route already has it (same rule as the numeric fields above).
   s_luciRegistro.clear();
   std::map<string, std::vector<int>> coloriDaRegistro; // for a registry without «Colori» (written before R20D)
   for (auto it = j["riepilogo"].begin(); it != j["riepilogo"].end(); ++it)
   {
      const string chiave = it.key();
      const size_t bar = chiave.find('|');
      if (bar == string::npos || !it.value().is_object() || it.value().value("tipo", ""s) != "luce")
         continue;
      if (chiave.substr(bar + 1).rfind("Script.", 0) == 0)
         continue;
      const string campo = lowerCase(chiave.substr(bar + 1));
      const nlohmann::json& r = it.value();
      LuceRegistro& lr = s_luciRegistro[chiave.substr(0, bar)];
      if (campo == "colori" && r.contains("valori") && r["valori"].is_array())
      {
         for (const auto& v : r["valori"])
         {
            const string t = v.get<string>();
            const size_t b = t.find('/');
            if (b == string::npos)
               continue;
            const std::pair<int, int> coppia { atoi(t.substr(0, b).c_str()), atoi(t.substr(b + 1).c_str()) };
            if (std::find(lr.coppie.begin(), lr.coppie.end(), coppia) == lr.coppie.end())
               lr.coppie.push_back(coppia);
         }
      }
      else if (campo == "color" && r.contains("valori") && r["valori"].is_array())
      {
         // a registry written before R20D has no «Colori»: the colours are read anyway (after the loop, so that a real
         // «Colori» always wins), the full colour is unknown
         for (const auto& v : r["valori"])
            coloriDaRegistro[chiave.substr(0, bar)].push_back(atoi(v.get<string>().c_str()));
      }
      else if ((campo == "x" || campo == "y") && r.contains("min") && r.contains("max"))
      {
         const float mn = r.value("min", 0.f), mx = r.value("max", 0.f);
         if (campo == "x")
         {
            lr.xmin = mn;
            lr.xmax = mx;
         }
         else
         {
            lr.ymin = mn;
            lr.ymax = mx;
         }
         lr.mobile |= fabsf(mx - mn) > 1.f; // more than one table unit: the script moves the light
      }
      else if (campo == "falloff" && r.contains("min") && r.contains("max"))
      {
         lr.fmin = r.value("min", 0.f);
         lr.fmax = r.value("max", 0.f);
      }
   }
   size_t luciColori = 0, luciMobili = 0;
   for (auto& e : s_luciRegistro)
   {
      LuceRegistro& lr = e.second;
      if (lr.coppie.empty())
         if (const auto itc = coloriDaRegistro.find(e.first); itc != coloriDaRegistro.end())
            for (const int c : itc->second)
               lr.coppie.emplace_back(c, -1);
      luciColori += lr.coppie.size() > 1;
      luciMobili += lr.mobile;
   }
   PLOGI << "Export2D: game registry " << PathToUTF8(p) << ": " << s_registroCampi.size() << " numeric fields to follow with poses, "
         << luciColori << " lights with several colours, " << luciMobili << " moving lights";
}

// The poses of every part: one grid over the fields of that part, within the declared cap of poses
static void CostruisciRegistro()
{
   LeggiRegistro();
   s_registroParti.clear();
   if (s_registroCampi.empty())
      return;
   std::vector<IEditable*> pezzi;
   for (RegistroCampo& c : s_registroCampi)
      if (std::find(pezzi.begin(), pezzi.end(), c.part) == pezzi.end())
         pezzi.push_back(c.part);
   for (IEditable* const p : pezzi)
   {
      RegistroParte rp;
      rp.part = p;
      for (RegistroCampo& c : s_registroCampi)
      {
         if (c.part != p)
            continue;
         c.pose = PosePerCampo(c);
         rp.campi.push_back(&c);
      }
      auto totale = [&rp]()
      {
         size_t t = 1;
         for (const RegistroCampo* const c : rp.campi)
            t *= (size_t)c->pose;
         return t;
      };
      const size_t tetto = (size_t)REGISTRO_MAX_POSE_PEZZO;
      while (totale() > tetto && rp.campi.size() > 1)
      {
         RegistroCampo* worst = *std::max_element(rp.campi.begin(), rp.campi.end(), [](const RegistroCampo* a, const RegistroCampo* b) { return a->pose < b->pose; });
         const int prima = worst->pose;
         worst->pose = std::max(2, worst->pose / 2);
         if (worst->pose == prima)
            break;
         PLOGI << "Export2D: registry '" << p->GetName() << "': " << totale() << " poses with every field, over the cap of " << tetto << " -> field "
               << worst->nome << " reduced from " << prima << " to " << worst->pose << " poses";
      }
      if (totale() > tetto)
         rp.campi[0]->pose = (int)tetto; // one field only, more poses than the cap
      // every combination of the poses of the fields, the last field running fastest
      std::vector<int> idx(rp.campi.size(), 0);
      for (;;)
      {
         std::vector<float> v(rp.campi.size(), 0.f);
         for (size_t k = 0; k < rp.campi.size(); k++)
         {
            const RegistroCampo* const c = rp.campi[k];
            if (c->angolo)
               v[k] = 360.f * (float)idx[k] / (float)c->pose;
            else
               v[k] = c->pose > 1 ? c->vmin + (c->vmax - c->vmin) * (float)idx[k] / (float)(c->pose - 1) : c->vmin;
         }
         rp.valori.push_back(v);
         int k = (int)rp.campi.size() - 1;
         for (; k >= 0; k--)
            if (++idx[k] < rp.campi[k]->pose)
               break;
            else
               idx[k] = 0;
         if (k < 0)
            break;
      }
      string desc;
      for (const RegistroCampo* const c : rp.campi)
         desc += (desc.empty() ? "" : " + ") + c->nome + " (" + std::to_string(c->pose) + ")";
      PLOGI << "Export2D: registry part '" << p->GetName() << "': " << rp.valori.size() << " poses = " << desc;
      s_registroParti.push_back(std::move(rp));
   }
}

// True when the registry saw changing a numeric field of this part: a part with poses of the registry is not frozen in the
// rest layer nor in the static prepass (its poses are the only picture of it, otherwise a double image)
static bool ParteDelRegistro(IEditable* const part)
{
   LeggiRegistro();
   for (const RegistroCampo& c : s_registroCampi)
      if (c.part == part)
         return true;
   return false;
}

// R18H: log (once) that a part with poses of the registry is kept out of the static prepass and of the rest layer
static void LogToltaDalFondo(IEditable* const part)
{
   static std::set<string> dette;
   if (part && dette.insert(part->GetName()).second)
      PLOGI << "Export2D: registry part '" << part->GetName() << "' kept out of the static prepass / rest layer (its poses are its only picture)";
}

// True when the registry already has (and will bake) this field of this part: the guessed turn of the script text is dropped
static bool HaCampoRegistro(IEditable* const part, const string& prop)
{
   const string basso = lowerCase(prop);
   for (const RegistroCampo& c : s_registroCampi)
      if (c.part == part && lowerCase(c.prop) == basso)
         return true;
   return false;
}

static void BuildJobs()
{
   s_jobs.clear();
   s_groups.clear();
   s_primitives.clear();
   s_flipperAngles.clear();
   s_lights.clear();
   LeggiRegistro(); // R18H: which numeric fields the game really changed (empty when there is no registry)
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemPrimitive)
         s_primitives.push_back(static_cast<Primitive*>(part));
   // Flippers: first the probes of all of them (early, while the table script surely runs), then the images
   std::vector<std::pair<IEditable*, int>> flippers;
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
   {
      if (part->GetItemType() != eItemFlipper || !(Passo("palette") || Passo("pezzi")))
         continue; // flipper probes are needed by 'pezzi' too: decorations moved with the flippers stay out of the rest layer
      HitFlipper* const hf = static_cast<Flipper*>(part)->GetHitFlipper();
      if (!hf)
         continue;
      const float a0 = hf->m_flipperMover.m_angleStart, a1 = hf->m_flipperMover.m_angleEnd;
      s_flipperAngles[part] = { a0, a1 };
      const int g = (int)s_groups.size();
      s_groups.push_back({ part, {}, {} });
      flippers.push_back({ part, g });
      // Probes then images of this flipper (probes all at the start gave worse results: the table script may not run yet)
      for (int rep = 0; rep < 2; rep++)
      {
         s_jobs.push_back({ part, part->GetName(), "flipper"s, -1, a0, g });
         s_jobs.push_back({ part, part->GetName(), "flipper"s, -1, a1, g });
      }
      // ONE image at rest, full quality: the 2D game turns it around the real pivot (owner 2026-11-28, D-030: no frame series)
      if (Passo("palette"))
         s_jobs.push_back({ part, part->GetName(), "flipper"s, 0, a0, g });
   }
   // Spinners and gates: one image per angle (probes first: decorations the script turns with them)
   s_moverRest.clear();
   if (Passo("pezzi"))
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
      {
         float rest, a0, a1;
         int steps;
         string kind;
         if (part->GetItemType() == eItemSpinner)
         {
            const HitSpinner* const hs = static_cast<Spinner*>(part)->GetHitSpinner();
            if (!hs)
               continue;
            rest = hs->m_spinnerMover.m_angle;
            a0 = hs->m_spinnerMover.m_angleMin;
            a1 = hs->m_spinnerMover.m_angleMax;
            steps = s_stepsSpinner;
            if (fabsf(a1 - a0) < 1e-3f) // free spinner: the whole turn
            {
               a0 = 0.f;
               a1 = (float)(2.0 * M_PI) * (float)(steps - 1) / (float)steps;
            }
            kind = "spinner";
         }
         else if (part->GetItemType() == eItemGate)
         {
            const Gate* const gate = static_cast<Gate*>(part);
            const HitGate* const hg = gate->GetHitGate();
            if (!hg)
               continue;
            rest = hg->m_gateMover.m_angle;
            a1 = hg->m_gateMover.m_angleMax;
            a0 = gate->m_d.m_twoWay ? -a1 : hg->m_gateMover.m_angleMin;
            steps = s_stepsGate;
            kind = "cancello";
         }
         else
            continue;
         s_moverRest[part] = rest;
         const int g = (int)s_groups.size();
         s_groups.push_back({ part, {}, {} });
         for (int rep = 0; rep < 2; rep++)
         {
            s_jobs.push_back({ part, part->GetName(), kind, -1, a0, g });
            s_jobs.push_back({ part, part->GetName(), kind, -1, (a0 + a1) * 0.5f, g });
         }
         // TWO images (D-030): step 0 = plate / wire flat (seen whole from above: the sprite the 2D game squeezes across the
         // axis), step 1 = hanging at rest (only measured: how thin the part looks from above, then dropped by the export)
         const bool free = kind == "spinner" && a1 - a0 > (float)M_PI;
         const float flat = free ? (float)(M_PI * 0.5) : std::clamp((float)(M_PI * 0.5), std::min(a0, a1), std::max(a0, a1));
         const float hang = free ? 0.f : std::clamp(0.f, std::min(a0, a1), std::max(a0, a1));
         (void)steps;
         s_jobs.push_back({ part, part->GetName(), kind, 0, flat, g });
         s_jobs.push_back({ part, part->GetName(), kind, 1, hang, g });
      }
   // Bumpers (ring up and down), targets (drop down, hit movement) and the plunger (its travel): one image per state
   s_stateRest.clear();
   if (Passo("pezzi"))
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
      {
         string kind;
         vector<float> values;
         float rest = 0.f;
         // R18D: the skirt of each pose of a bumper (empty for every other kind of part)
         struct SkirtPose { bool tilted = false; float hx = 0.f, hy = 0.f, rx = 0.f, ry = 0.f; };
         vector<SkirtPose> skirt;
         if (part->GetItemType() == eItemBumper)
         {
            Bumper* const b = static_cast<Bumper*>(part);
            if (!b->GetHitCircle())
               continue;
            kind = "bumper";
            // R18D: ring levels crossed with the skirt inclinations, both measured on this table and this camera (BumperPoses).
            // The rest state of a bumper is ring up and skirt straight, so that is what every other part is baked with.
            for (const BumperPose& p : BumperPoses(*b))
            {
               values.push_back(p.ring);
               skirt.push_back({ p.tilted, p.hitX, p.hitY, p.rotx, p.roty });
            }
            rest = 0.f;
         }
         else if (part->GetItemType() == eItemHitTarget)
         {
            const HitTarget* const t = static_cast<HitTarget*>(part);
            const int type = (int)t->m_d.m_targetType;
            kind = "bersaglio";
            if (type == DropTargetBeveled || type == DropTargetSimple || type == DropTargetFlatSimple)
               values = { 0.f, -13.f, -26.f, -39.f, -HitTarget::DROP_TARGET_LIMIT };
            else
               values = { 0.f, 4.333f, 8.667f, 13.f };
            rest = t->GetAnimOffset();
         }
         else if (part->GetItemType() == eItemTrigger)
         {
            // Visible triggers (rollover wires, buttons, stars): one image per state of the VPX animation (up at rest, pressed
            // down by the ball), so that they are no longer painted at rest in the rest layer (2026-12-02)
            Trigger* const tr = static_cast<Trigger*>(part);
            if (!tr->m_d.m_visible || tr->m_d.m_shape == TriggerNone)
               continue;
            const float limit = tr->GetAnimLimit();
            kind = "trigger";
            values = { 0.f, -limit * 0.5f, -limit };
            rest = tr->GetAnimOffset();
         }
         else if (part->GetItemType() == eItemPlunger)
         {
            const HitPlunger* const hp = static_cast<Plunger*>(part)->GetHitPlunger();
            if (!hp)
               continue;
            kind = "lanciatore";
            // R18B: the poses cover the travel the plunger really makes and the rest position is one of them (see PlungerPoses)
            values = PlungerPoses(*static_cast<Plunger*>(part), hp->m_plungerMover);
            rest = values.front();
         }
         else
            continue;
         s_stateRest[part] = rest;
         const int g = (int)s_groups.size();
         s_groups.push_back({ part, {}, {} });
         for (size_t k = 0; k < values.size(); k++)
         {
            s_jobs.push_back({ part, part->GetName(), kind, (int)k, values[k], g });
            if (k < skirt.size())
            {
               SpriteJob& job = s_jobs.back();
               job.skirtTilted = skirt[k].tilted;
               job.skirtHitX = skirt[k].hx;
               job.skirtHitY = skirt[k].hy;
               job.skirtRotX = skirt[k].rx;
               job.skirtRotY = skirt[k].ry;
            }
         }
      }
   // Parts shown / hidden by the table script (2026-11-29): two images each, 0 = hidden (empty), 1 = shown, also when the
   // part is invisible at the start (pieces that appear only in some missions)
   FindScriptParts();
   if (Passo("pezzi"))
      for (const ScriptPart& sp : s_scriptParts)
      {
         const int g = (int)s_groups.size();
         bool any = false;
         if (sp.visible || sp.dropped || !sp.moved.empty())
         {
            // shown / hidden; a part only MOVED by the script gets its «shown» image (moved as one image by the game)
            s_groups.push_back({ sp.part, {}, { sp.part } });
            any = true;
            if (sp.visible || sp.dropped)
               s_jobs.push_back({ sp.part, sp.part->GetName(), "script"s, 0, 0.f, g });
            s_jobs.push_back({ sp.part, sp.part->GetName(), "script"s, 1, 1.f, g });
         }
         if (!sp.images.empty())
         {
            const int gi = any ? g : (int)s_groups.size();
            if (!any)
               s_groups.push_back({ sp.part, {}, { sp.part } });
            any = true;
            for (size_t k = 0; k < sp.images.size(); k++)
               s_jobs.push_back({ sp.part, sp.part->GetName(), "script_img"s, (int)k, (float)k, gi });
         }
         if (!sp.spinProp.empty() && !HaCampoRegistro(sp.part, sp.spinProp)) // R18H: the measured poses win over the guessed turn
         {
            const int gr = any ? g : (int)s_groups.size();
            if (!any)
               s_groups.push_back({ sp.part, {}, { sp.part } });
            for (int k = 0; k < 12; k++)
               s_jobs.push_back({ sp.part, sp.part->GetName(), "script_rot"s, k, k * 30.f, gr });
         }
      }
   // R18H (07/12/2026): the parts whose NUMERIC fields the game registry saw changing (heights of ramps and surfaces,
   // rotations and translations of the primitives, rotations of the flashers): one image per value of every field. The part
   // is shown as it appears with those values applied through its own script properties, all the other parts at rest.
   CostruisciRegistro();
   if (Passo("pezzi"))
      for (size_t i = 0; i < s_registroParti.size(); i++)
      {
         const RegistroParte& rp = s_registroParti[i];
         const int g = (int)s_groups.size();
         s_groups.push_back({ rp.part, {}, { rp.part } });
         for (size_t k = 0; k < rp.valori.size(); k++)
         {
            SpriteJob job { rp.part, rp.part->GetName(), "registro"s, (int)k, 0.f, g };
            job.posaRegistro = (int)k;
            s_jobs.push_back(job);
         }
      }
   // R21O (08/12/2026): a primitive the script or the game registry moves in X / Y / Z and that has no image of its own yet
   // (neither a script part nor a registry pose): one image at its reference pose, which the 2D game translates.
   if (Passo("pezzi"))
      for (const ParteMobile& m : s_mobili)
         if (m.part && !ScriptPartOf(m.part) && !ParteDelRegistro(m.part))
         {
            PLOGI << "Export2D: primitive '" << m.part->GetName() << "' moves in X/Y/Z (" << m.origine << "): baked at " << m.rif[0] << ", " << m.rif[1] << ", "
                  << m.rif[2] << " and translated by the 2D game (its pose in the .vpx is " << m.riposo[0] << ", " << m.riposo[1] << ", " << m.riposo[2] << ')';
            const int g = (int)s_groups.size();
            s_groups.push_back({ m.part, {}, { m.part } });
            s_jobs.push_back({ m.part, m.part->GetName(), "script"s, 1, 1.f, g });
         }
   // All the other moving parts (bumpers, targets, toys, kickers...) at rest, in one layer (lights off)
   if (Passo("pezzi") && !g_pplayer->m_ptable->GetParts().empty())
   {
      const int g = (int)s_groups.size();
      s_groups.push_back({ g_pplayer->m_ptable->GetParts()[0], {}, {} });
      s_jobs.push_back({ g_pplayer->m_ptable->GetParts()[0], "riposo"s, "riposo"s, 0, 0.f, g });
      // Same layer again, depth only, with depth writing forced on (transparent ramps and covers too): the ball passes under them
      s_jobs.push_back({ g_pplayer->m_ptable->GetParts()[0], "riposo"s, "riposo"s, 1, 0.f, g });
      // Same layer again, normal depth, without the see-through parts: the top of the opaque parts
      s_jobs.push_back({ g_pplayer->m_ptable->GetParts()[0], "riposo"s, "riposo"s, 2, 0.f, g });
      s_restGroup = g;
      // Each see-through part of the layer alone, depth forced on: where it covers the opaque top and how much.
      // R16Z (06/12/2026): twice per part, over a flat black background and then over a flat white one, so that its real
      // transmission is measured from the two captures instead of being guessed from the material opacity.
      int nt = 0;
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (const float op = PartOpacity(part); op < 0.999f)
         {
            const int gt = (int)s_groups.size();
            s_groups.push_back({ part, {}, {} });
            SpriteJob nero { part, part->GetName(), "trasparente"s, nt, op, gt };
            nero.bg = 1; // black frame: writes the depth of the part and queues the measured transmission file
            s_jobs.push_back(nero);
            SpriteJob bianco = nero;
            bianco.bg = 2; // white frame: only the colour is used (T), no file and no sprite entry of its own
            s_jobs.push_back(bianco);
            nt++;
         }
      PLOGI << "Export2D: " << nt << " see-through parts to bake for the transparency map";
   }
   // Lights: each one alone at full intensity (all the others off), as an additive image over the static table
   // Each light is baked with every part at rest in the scene (bumper caps, targets, toys lit by it), against the same
   // scene with all lights off (first job): the image holds the light glow on the moving parts too
   // Flashers (R16J, 2026-12-06): baked like the lights, so VPX draws the REAL flasher (image B, filter, opacity, blend
   // mode, tonemap, bloom: exact by construction). The ones the script changes stay drawn live by the game, as before.
   FindFlasherDynamics();
   std::vector<Flasher*> flaCuoci;
   nlohmann::json flaRegistro = nlohmann::json::array();
   {
      const char* const v = std::getenv("VPX_EXPORT2D_FLASHER");
      const bool acceso = v && *v == '1'; // OFF by default (owner 06/12/2026): on only with VPX_EXPORT2D_FLASHER=1
      if (Passo("luci"))
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
         {
            if (part->GetItemType() != eItemFlasher)
               continue;
            Flasher* const fl = static_cast<Flasher*>(part);
            const FlasherData& d = fl->m_d;
            std::string motivo;
            std::string dinamico; // the properties the script writes, empty = not dynamic
            if (const auto it = s_flaProps.find(lowerCase(part->GetName())); it != s_flaProps.end())
            {
               for (const string& pr : it->second)
                  dinamico += (dinamico.empty() ? "" : " ") + pr;
            }
            if (!acceso)
               motivo = "cottura dei flasher spenta: VPX_EXPORT2D_FLASHER=1 per accenderla";
            else if (!d.m_isVisible)
               motivo = "invisibile";
            else if (!dinamico.empty())
               motivo = "dinamico: lo script scrive " + dinamico;
            else if (d.m_renderMode != FlasherData::RenderMode::FLASHER)
               motivo = "modalità DMD / display: cambia ogni fotogramma";
            else if (d.m_color == 0 || d.m_alpha == 0 || d.m_intensity_scale == 0.f)
               motivo = "spento: colore, opacità o scala di intensità a 0";
            flaRegistro.push_back({ { "nome", part->GetName() }, { "cotto", motivo.empty() }, { "motivo", motivo },
               { "immagine_a", string(d.m_szImageA.begin(), d.m_szImageA.end()) }, { "immagine_b", string(d.m_szImageB.begin(), d.m_szImageB.end()) },
               { "colore", (int)d.m_color }, { "opacita", (int)d.m_alpha }, { "scala_intensita", d.m_intensity_scale },
               { "add_blend", (int)d.m_addBlend }, { "modalita", (int)d.m_renderMode }, { "lightmap", string(d.m_szLightmap.begin(), d.m_szLightmap.end()) },
               { "altezza", d.m_height } });
            if (!motivo.empty())
               continue;
            const int g = (int)s_groups.size();
            s_groups.push_back({ part, {}, { part } });
            if (CoppieAccese())
               s_jobs.push_back({ part, "coppia"s, "luce_rif_p"s, 0, 0.f, g }); // PAIR: reference right before the flasher
            s_jobs.push_back({ part, part->GetName(), "flasher"s, 0, 1.f, g });
            flaCuoci.push_back(fl);
         }
   }
   s_lightRef.clear();
   {
      // Reference for the lights and the flashers: the same scene with every light off and no flasher drawn. Needed also
      // when the table has no light at all but has flashers to bake
      bool serve = !flaCuoci.empty();
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetItemType() == eItemLight && static_cast<Light*>(part)->m_d.m_visible)
            serve = true;
      const char* const v = std::getenv("VPX_EXPORT2D_LUCI");
      if (Passo("luci") && !(v && *v == '0') && serve)
      {
         IEditable* ancora = nullptr;
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
            if (part->GetItemType() == eItemLight && static_cast<Light*>(part)->m_d.m_visible)
            {
               ancora = part;
               break;
            }
         if (!ancora)
            for (IEditable* part : g_pplayer->m_ptable->GetParts())
               if (part->GetItemType() == eItemLight)
               {
                  ancora = part;
                  break;
               }
         if (!ancora && !g_pplayer->m_ptable->GetParts().empty())
            ancora = g_pplayer->m_ptable->GetParts()[0];
         if (ancora)
         {
            const int g = (int)s_groups.size();
            s_groups.push_back({ ancora, {}, {} });
            s_jobs.push_back({ ancora, "luci_spente"s, "luce_rif"s, 0, 0.f, g });
         }
      }
   }
   if (Passo("luci"))
   {
      nlohmann::json j;
      j["nota"] = "flasher cotti = disegnati da VPX in cottura (immagine, filtri, opacità, tonemap, bloom esatti) e nel gioco "
                  "scalati con l'opacità corrente; dinamici = lo script ne cambia immagine / posizione / altezza / rotazione / colore: restano dal vivo";
      j["flasher"] = flaRegistro;
      std::error_code ec2;
      std::filesystem::create_directories(s_folder, ec2);
      std::ofstream ff(s_folder / "flasher.json", std::ios::trunc);
      ff << j.dump(2) << "\n";
      int cotti = 0;
      string dinamici;
      for (const auto& r : flaRegistro)
      {
         if (r.value("cotto", false))
            cotti++;
         else if (r.value("motivo", ""s).rfind("dinamico", 0) == 0)
            dinamici += (dinamici.empty() ? "" : ", ") + r.value("nome", ""s);
      }
      PLOGI << "Export2D: " << cotti << " flashers to bake, " << (int)flaRegistro.size() - cotti << " left live (" << (flaRegistro.size() ? "see flasher.json" : "") << ')';
      PLOGI << "Export2D: dynamic flashers (script changes image / X / Y / Height / Rot / Color): " << (dinamici.empty() ? "none"s : dinamici);
   }
   s_luciColori0.clear();
   if (const char* const v = std::getenv("VPX_EXPORT2D_LUCI"); Passo("luci") && !(v && *v == '0'))
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetItemType() == eItemLight)
         {
            Light* const light = static_cast<Light*>(part);
            s_lights.push_back(light);
            if (!light->m_d.m_visible)
               continue;
            // R20D (07/12/2026): one image per colour pair the game registry saw on this light (a single colour keeps the
            // job of before, byte for byte). The colours of every light are saved here and put back by every job, so the
            // bake leaves the table exactly as it found it. The point where the light stands now is the «rif» of a moving
            // light: the 2D game translates the baked image from there to the live position.
            s_luciColori0[light] = { light->m_d.m_color, light->m_d.m_color2 };
            std::vector<std::pair<int, int>> coppie;
            if (const auto itr = s_luciRegistro.find(light->GetName()); itr != s_luciRegistro.end())
            {
               itr->second.part = light;
               itr->second.rifX = light->m_d.m_vCenter.x;
               itr->second.rifY = light->m_d.m_vCenter.y;
               itr->second.rifZ = light->m_d.m_bulbHaloHeight;
               itr->second.falloff = light->m_d.m_falloff;
               if (itr->second.coppie.size() > 1)
                  for (const std::pair<int, int>& c : itr->second.coppie)
                     if (c.first != 0 || c.second > 0) // 0/0 = light off: an empty image, nothing to bake
                        coppie.push_back(c);
            }
            const int g = (int)s_groups.size();
            s_groups.push_back({ part, {}, { part } });
            // PAIR, only with VPX_EXPORT2D_COPPIE=1 (off by default, R16Q): the reference (everything off) in the frame
            // right before the light, so the difference holds only the light even if the table script changes the table
            // between two jobs (R16J3, 06/12/2026)
            if (coppie.empty())
            {
               if (CoppieAccese())
                  s_jobs.push_back({ part, "coppia"s, "luce_rif_p"s, 0, 0.f, g });
               s_jobs.push_back({ part, part->GetName(), "luce"s, 0, 1.f, g });
            }
            else
               for (size_t k = 0; k < coppie.size(); k++)
               {
                  if (CoppieAccese())
                     s_jobs.push_back({ part, "coppia"s, "luce_rif_p"s, 0, 0.f, g });
                  SpriteJob job { part, part->GetName(), "luce"s, (int)k, 1.f, g };
                  job.colore = coppie[k].first;
                  job.colorePieno = coppie[k].second;
                  s_jobs.push_back(job);
               }
         }
   // R20D: the moving lights, said in the log: the rectangle of their shape, whether the whole run the registry saw stays
   // inside it (the halo is complete only while the light stays inside its own shape: outside it, a DECLARED limit, no
   // correction), where it is baked and with which falloff (the falloff of the .vpx, never forced, with the run seen).
   if (Passo("luci"))
      for (const auto& e : s_luciRegistro)
      {
         const LuceRegistro& lr = e.second;
         if (!lr.part || !lr.mobile)
            continue;
         float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
         for (const auto& pt : lr.part->m_curve.GetPoints())
         {
            x0 = std::min(x0, pt->GetX());
            x1 = std::max(x1, pt->GetX());
            y0 = std::min(y0, pt->GetY());
            y1 = std::max(y1, pt->GetY());
         }
         const bool dentro = lr.xmin >= x0 && lr.xmax <= x1 && lr.ymin >= y0 && lr.ymax <= y1;
         PLOGI << "Export2D: moving light '" << e.first << "': shape x " << x0 << ".." << x1 << " y " << y0 << ".." << y1 << ", registry run x " << lr.xmin
               << ".." << lr.xmax << " y " << lr.ymin << ".." << lr.ymax << ", falloff " << lr.falloff << " (registry " << lr.fmin << ".." << lr.fmax
               << "), baked at " << lr.rifX << ", " << lr.rifY << " halo height " << lr.rifZ
               << (dentro ? ": the recorded run stays inside the shape" : ": DECLARED LIMIT, the recorded run goes OUTSIDE the shape of the light");
      }
   // Flashers to bake were queued BEFORE the lights: their visibility is driven by the table script (FlashForMs), and a
   // flasher is only drawn while the script has it on (after the 189 light jobs most of them were already off)
   // Ball: the real VPX ball (metal, reflections) at a grid of playfield positions
   s_ballPos.clear();
   if (Passo("palla"))
   {
      const PinTable* const t = g_pplayer->m_ptable;
      // R20D: one grid of positions FOR EVERY appearance of the ball the registry saw (variant 0 = the one of the table now,
      // always first). Same positions as before, so the images of variant 0 are exactly the ones of the bake of before.
      LeggiVariantiPalla();
      const float fx[3] = { 0.3f, 0.5f, 0.7f }, fy[6] = { 0.15f, 0.3f, 0.45f, 0.6f, 0.75f, 0.88f };
      for (size_t v = 0; v < s_pallaVarianti.size(); v++)
         for (float y : fy)
            for (float x : fx)
            {
               s_ballPos.push_back(Vertex3Ds(t->m_left + (t->m_right - t->m_left) * x, t->m_top + (t->m_bottom - t->m_top) * y, 25.f));
               const int g = (int)s_groups.size();
               s_groups.push_back({ t->GetParts()[0], {}, {} });
               SpriteJob job { t->GetParts()[0], "palla"s, "palla"s, (int)s_ballPos.size() - 1, (float)(s_ballPos.size() - 1), g };
               job.pallaVariante = (int)v;
               s_jobs.push_back(job);
            }
   }
   s_jobIdx = 0;
   // Each step has its own sprite folder and list: redoing one step replaces only its files
   std::error_code ec;
   std::filesystem::remove(s_folder / "sprite.json", ec); // single list of the first version
   s_spritesJson.clear();
   s_spritesWritten.clear();
   for (const char* const passo : PASSI)
      if (string(passo) != "fondo" && Passo(passo))
      {
         std::filesystem::remove_all(s_folder / "sprite" / passo, ec);
         std::filesystem::create_directories(s_folder / "sprite" / passo, ec);
         s_spritesJson[passo] = "{\n  \"formato_versione\": 1,\n  \"larghezza\": " + std::to_string(s_width) + ",\n  \"altezza\": " + std::to_string(s_height) + ",\n  \"sprite\": [\n";
         s_spritesWritten[passo] = 0;
      }
   PLOGI << "Export2D: " << s_jobs.size() << " sprite jobs, " << s_primitives.size() << " primitives watched";
}

static void SetPrimitiveTransform(Primitive* p, const float* v)
{
   p->m_d.m_vPosition = Vertex3Ds(v[0], v[1], v[2]);
   p->m_d.m_vSize = Vertex3Ds(v[3], v[4], v[5]);
   for (int k = 0; k < 9; k++)
      p->m_d.m_aRotAndTra[k] = v[6 + k];
}

// R20D (07/12/2026): the ball appearances read from the game registry («tavolo|Palla»), variant 0 = the table as it is now.
// No registry, or a registry without the field: only variant 0, i.e. exactly the bake of before.
static void LeggiVariantiPalla()
{
   s_pallaVarianti.clear();
   const PinTable* const t = g_pplayer ? g_pplayer->m_ptable : nullptr;
   if (!t)
      return;
   PallaVariante v0;
   v0.immagine = t->m_ballImage;
   v0.decalMode = t->m_BallDecalMode;
   v0.decal = t->m_ballImageDecal;
   s_pallaVarianti.push_back(v0);
   const std::filesystem::path p = s_folder / "registro_gioco.json";
   std::error_code ec;
   if (!std::filesystem::exists(p, ec))
   {
      PLOGI << "Export2D: no game registry: the ball is baked with the appearance of the table now (" << v0.immagine << ')';
      return;
   }
   nlohmann::json j;
   try
   {
      std::ifstream f(p);
      f >> j;
   }
   catch (const std::exception&)
   {
      return;
   }
   if (!j.contains("riepilogo") || !j["riepilogo"].is_object() || !j["riepilogo"].contains("tavolo|Palla"))
      return;
   const nlohmann::json& r = j["riepilogo"]["tavolo|Palla"];
   if (!r.contains("valori") || !r["valori"].is_array())
      return;
   for (const auto& v : r["valori"])
   {
      const string t2 = v.get<string>();
      const size_t b1 = t2.find('|');
      if (b1 == string::npos)
         continue;
      const size_t b2 = t2.find('|', b1 + 1);
      if (b2 == string::npos)
         continue;
      PallaVariante pv;
      pv.immagine = t2.substr(0, b1);
      pv.decalMode = t2.substr(b1 + 1, b2 - b1 - 1) == "1";
      pv.decal = t2.substr(b2 + 1);
      const bool gia = std::any_of(s_pallaVarianti.begin(), s_pallaVarianti.end(), [&](const PallaVariante& x)
         { return x.immagine == pv.immagine && x.decalMode == pv.decalMode && x.decal == pv.decal; });
      if (!gia)
         s_pallaVarianti.push_back(pv);
   }
   PLOGI << "Export2D: ball appearances in the game registry: " << s_pallaVarianti.size() << " (first = the table now: \"" << v0.immagine << "\" decal mode " << (v0.decalMode ? 1 : 0) << " decal \"" << v0.decal << "\")";
}

static void ApplyJobState(const SpriteJob& job)
{
   // Every flipper at rest, the baked one held at the job angle: start = end = angle, so that the physics keeps it there
   // and the script (flipper animate events, timers) moves its decorations to the same angle
   for (const auto& [part, angles] : s_flipperAngles)
   {
      HitFlipper* const hf = static_cast<Flipper*>(part)->GetHitFlipper();
      const float a = part == job.part ? job.value : angles.first;
      hf->m_flipperMover.SetStartAngle(a);
      hf->m_flipperMover.SetEndAngle(a);
      hf->m_flipperMover.m_angleCur = a;
      hf->m_flipperMover.m_angleSpeed = 0.f;
      hf->m_flipperMover.m_angularMomentum = 0.f;
   }
   for (const auto& [part, rest] : s_moverRest)
   {
      const float a = part == job.part ? job.value : rest;
      if (part->GetItemType() == eItemSpinner)
      {
         if (HitSpinner* const hs = static_cast<Spinner*>(part)->GetHitSpinner())
         {
            hs->m_spinnerMover.m_angle = a;
            hs->m_spinnerMover.m_anglespeed = 0.f;
         }
      }
      else if (HitGate* const hg = static_cast<Gate*>(part)->GetHitGate())
      {
         hg->m_gateMover.m_angle = a;
         hg->m_gateMover.m_anglespeed = 0.f;
      }
   }
   for (const auto& [part, rest] : s_stateRest)
   {
      SetPartState(part, part == job.part ? job.value : rest);
      // R18D (07/12/2026): the skirt is part of the baked state of a bumper, so it is set for every job: the pose of the
      // job on the bumper being baked, straight on all the others (and on this one when the pose is the straight one).
      if (part->GetItemType() == eItemBumper)
         if (Bumper* const b = static_cast<Bumper*>(part))
         {
            if (part == job.part && job.skirtTilted)
               b->SetSkirtHitForExport2D(b->m_d.m_vCenter.x + job.skirtHitX, b->m_d.m_vCenter.y + job.skirtHitY);
            else
               b->SetSkirtStraightForExport2D();
         }
   }
   for (const ScriptPart& sp : s_scriptParts) // parts of the script: as at the start, the baked one in its state
   {
      const bool mine = job.part == sp.part && IsScriptKind(job.kind);
      if (sp.visible || sp.dropped)
      {
         if (mine && job.kind == "script")
            SetScriptState(sp, job.value > 0.5f);
         else if (mine)
            SetScriptState(sp, true); // image / turn of a part shown by the script: shown
         else
         {
            if (sp.visible)
               SetBoolProp(sp.part, L"Visible", sp.startVisible);
            if (sp.dropped)
               SetBoolProp(sp.part, L"IsDropped", sp.startDropped);
         }
      }
      // moved parts: as at the start (the game moves them), the turning one at the angle of the frame
      for (const auto& [mp, v0] : sp.startMoved)
         SetFloatProp(sp.part, mp, mine && job.kind == "script_rot" && mp == sp.spinProp ? job.value : v0);
      if (!sp.imageProp.empty())
         SetStringProp(sp.part, sp.imageProp, mine && job.kind == "script_img" && job.step >= 0 && job.step < (int)sp.images.size() ? sp.images[job.step] : sp.startImage);
   }
   // R21O (08/12/2026): the parts the script moves in X / Y / Z are baked AT THEIR REFERENCE POSE in their own images (so the
   // picture holds the part where the script shows it, on the playfield and not under it), and at the pose of the .vpx in
   // every other image (so they are not painted by mistake into the rest layer or into another part's image).
   for (const ParteMobile& m : s_mobili)
   {
      const bool mia = job.part == m.part && job.kind != "riposo" && job.kind != "palla" && job.kind != "luce" && job.kind != "luce_alone"
         && job.kind != "flasher" && job.kind != "flasher_alone";
      for (int k = 0; k < 3; k++)
         SetFloatProp(m.part, ASSI[k], mia ? m.rif[k] : m.riposo[k]);
      // a part that is not a script part of the text (it is here only because of the registry) is shown for its own image
      if (mia && job.kind == "script" && !ScriptPartOf(m.part))
         SetBoolProp(m.part, L"Visible", true);
      else if (!mia)
         SetBoolProp(m.part, L"Visible", m.visibile0);
   }
   // R18H (07/12/2026): the numeric fields of the game registry. The part being baked takes the values of its pose; every
   // other part takes the value it has in the .vpx (the one every other image was baked with), so the table is left exactly
   // as it was found when the baking ends.
   for (const RegistroParte& rp : s_registroParti)
   {
      const bool mine = IsRegistroKind(job.kind) && job.posaRegistro >= 0 && job.group >= 0 && job.group < (int)s_groups.size() && s_groups[job.group].part == rp.part;
      for (size_t k = 0; k < rp.campi.size(); k++)
      {
         const RegistroCampo* const c = rp.campi[k];
         const float v = mine && job.posaRegistro < (int)rp.valori.size() && k < rp.valori[job.posaRegistro].size() ? rp.valori[job.posaRegistro][k] : c->riposo;
         SetFloatProp(c->part, c->prop, v);
      }
   }
   // R20D (07/12/2026): the colours of the job. A light with several images takes the colour pair of the image being
   // captured (the script writes the colours at every frame, so they are forced here every frame, exactly like the
   // intensity below); every other light is put back to the colours it had when the bake started.
   {
      Light* const jobLuce = job.kind == "luce" && job.part && job.part->GetItemType() == eItemLight ? static_cast<Light*>(job.part) : nullptr;
      for (const auto& c : s_luciColori0)
      {
         Light* const light = c.first;
         const bool mia = light == jobLuce && job.colore >= 0;
         const COLORREF col = mia ? (COLORREF)job.colore : c.second.first;
         const COLORREF col2 = mia && job.colorePieno >= 0 ? (COLORREF)job.colorePieno : c.second.second;
         if (light->m_d.m_color != col)
            light->m_d.m_color = col;
         if (light->m_d.m_color2 != col2)
            light->m_d.m_color2 = col2;
      }
   }
   for (Light* light : s_lights)
   {
      light->m_export2DIntensity = job.kind == "palla" ? -1.f : (job.kind == "luce" && light == job.part) ? light->m_d.m_intensity * light->m_d.m_intensity_scale : 0.f;
      if (job.kind == "luce" && light == job.part)
         s_luceCotta = light->m_export2DIntensity; // R20D: the intensity this image is really cooked at (written in the frame)
   }
   if (job.kind == "flasher" && job.part && job.part->GetItemType() == eItemFlasher)
   {
      // A flasher can follow a light ('lightmap'): here it is baked at FULL intensity (that light at full, not drawn), the
      // 2D game scales the baked image with the current opacity / full opacity (R16J, 2026-12-06)
      const FlasherData& fd = static_cast<const Flasher*>(job.part)->m_d;
      if (!fd.m_szLightmap.empty())
         if (const Light* const lm = g_pplayer->m_ptable->GetLight(fd.m_szLightmap))
            for (Light* light : s_lights)
               if (light == lm)
                  light->m_export2DIntensity = light->m_d.m_intensity * light->m_d.m_intensity_scale;
   }
   // Flipper image: the linked decorations are placed by the baking, interpolated between their 'down' and 'up' states
   if (job.kind == "flipper" && job.step >= 0)
   {
      const SpriteGroup& grp = s_groups[job.group];
      const auto& ang = s_flipperAngles[job.part];
      const float t = ang.second != ang.first ? (job.value - ang.first) / (ang.second - ang.first) : 0.f;
      for (size_t n = 0; n < grp.linkIdx.size(); n++)
      {
         float v[16];
         for (int k = 0; k < 16; k++)
            v[k] = grp.linkDown[n][k] + (grp.linkUp[n][k] - grp.linkDown[n][k]) * t;
         SetPrimitiveTransform(s_primitives[grp.linkIdx[n]], v);
      }
   }
   if (job.kind == "palla" && s_bakeBall)
   {
      // R20D: the appearance of this variant, given to the ball as VPX gives it to a NEW ball (Ball::RenderSetup reads the
      // three fields of the table and ResolveImages() turns them into the image and the decal); written every frame, so the
      // table script cannot change it in the middle of the capture.
      if (job.pallaVariante >= 0 && job.pallaVariante < (int)s_pallaVarianti.size())
      {
         const PallaVariante& pv = s_pallaVarianti[job.pallaVariante];
         if (s_bakeBall->m_d.m_szImage != pv.immagine || s_bakeBall->m_d.m_decalMode != pv.decalMode || s_bakeBall->m_d.m_imageDecal != pv.decal)
         {
            s_bakeBall->m_d.m_szImage = pv.immagine;
            s_bakeBall->m_d.m_decalMode = pv.decalMode;
            s_bakeBall->m_d.m_imageDecal = pv.decal;
            s_bakeBall->ResolveImages();
         }
      }
      s_bakeBall->SetPosition(s_ballPos[job.step]);
      s_bakeBall->SetVelocity(vec3(0.f, 0.f, 0.f));
   }
   // R21O (TEST ONLY, off unless VPX_EXPORT2D_DIAG_PEZZO=<name>): the state the part is left in for its own image
   if (const char* const dg = std::getenv("VPX_EXPORT2D_DIAG_PEZZO"); dg != nullptr && *dg != '\0' && job.part != nullptr && job.name == dg)
   {
      bool vis = false;
      GetBoolProp(job.part, L"Visible", vis);
      string stato = "nessun ScriptPart";
      for (const ScriptPart& sp : s_scriptParts)
         if (sp.part == job.part)
         {
            string mv;
            for (const auto& [mp, v0] : sp.startMoved)
               mv += (mv.empty() ? "" : ", ") + mp + "=" + std::to_string(v0);
            stato = "ScriptPart(visible " + std::to_string(sp.visible ? 1 : 0) + ", dropped " + std::to_string(sp.dropped ? 1 : 0) + ", startVisible "
               + std::to_string(sp.startVisible ? 1 : 0) + ", moved " + mv + ')';
            break;
         }
      PLOGI << "Export2D DIAG job " << job.kind << " step " << job.step << " '" << job.name << "': Visible " << (vis ? 1 : 0) << " X " << GetFloatProp(job.part, "X")
            << " Y " << GetFloatProp(job.part, "Y") << " Z " << GetFloatProp(job.part, "Z") << " | mobili " << s_mobili.size() << " | " << stato;
   }
}

static void ResolveGroup(SpriteGroup& grp)
{
   if (grp.resolved)
      return;
   grp.resolved = true;
   grp.drawn.clear();
   const ItemTypeEnum type = grp.part->GetItemType();
   const bool visible = type == eItemFlipper ? static_cast<Flipper*>(grp.part)->m_d.m_visible
                      : type == eItemSpinner ? static_cast<Spinner*>(grp.part)->m_d.m_visible : static_cast<Gate*>(grp.part)->m_d.m_visible;
   if (visible)
      grp.drawn.push_back(grp.part);
   const Flipper* const flipper = type == eItemFlipper ? static_cast<const Flipper*>(grp.part) : nullptr;
   const float reach = flipper ? std::max(flipper->m_d.m_FlipperRadiusMax, flipper->m_d.m_FlipperRadius) + 2.f * flipper->m_d.m_BaseRadius : 0.f;
   if (grp.probes.size() >= 2)
      for (size_t i = 0; i < s_primitives.size(); i++)
      {
         // Linked: changes between any 'down' probe (even index) and any 'up' probe (odd index)
         bool moved = false;
         for (size_t a = 0; a < grp.probes.size(); a += 2)
            for (size_t b = 1; b < grp.probes.size(); b += 2)
               for (int k = 0; k < 16; k++)
                  moved |= fabsf(grp.probes[a][i * 16 + k] - grp.probes[b][i * 16 + k]) > 1e-4f;
         // ...and stays the same when the same state comes again (2026-11-28, every table): a decoration the script moves on
         // its own (timer) changes between probes of the same state too, so it is not linked to this part (before, such a
         // decoration was baked in the images of EVERY flipper, spinner and gate, making them huge)
         bool selfMoving = false;
         for (size_t a = 0; a + 2 < grp.probes.size(); a++)
            for (int k = 0; k < 16; k++)
               selfMoving |= fabsf(grp.probes[a][i * 16 + k] - grp.probes[a + 2][i * 16 + k]) > 1e-4f;
         if (moved && selfMoving)
         {
            PLOGI << "Export2D: primitive '" << s_primitives[i]->GetName() << "' moves by itself (script), not linked to '" << grp.part->GetName() << "'";
            continue;
         }
         // Fallback: a primitive that moves during the baking and sits on the flipper pivot (script timers may miss the probes)
         if (!moved && flipper && i < s_everMoved.size() && s_everMoved[i])
         {
            const Vertex3Ds& pp = s_primitives[i]->m_d.m_vPosition;
            moved = sqrtf(sqrf(pp.x - flipper->m_d.m_Center.x) + sqrf(pp.y - flipper->m_d.m_Center.y)) < reach;
         }
         if (moved)
         {
            // Probe pair where it changed: drives the decoration during the images
            for (size_t a = 0; a + 1 < grp.probes.size(); a += 2)
            {
               bool d = false;
               for (int k = 0; k < 16; k++)
                  d |= fabsf(grp.probes[a][i * 16 + k] - grp.probes[a + 1][i * 16 + k]) > 1e-4f;
               if (d)
               {
                  grp.linkIdx.push_back(i);
                  grp.linkDown.emplace_back(grp.probes[a].begin() + i * 16, grp.probes[a].begin() + i * 16 + 16);
                  grp.linkUp.emplace_back(grp.probes[a + 1].begin() + i * 16, grp.probes[a + 1].begin() + i * 16 + 16);
                  break;
               }
            }
            grp.drawn.push_back(s_primitives[i]);
            PLOGI << "Export2D: primitive '" << s_primitives[i]->GetName() << "' moves with '" << grp.part->GetName() << "'";
         }
      }
}

// ---------------------------------------------------------------------------------------------------------------------
// Asset register (registro.json): for each step, when it was made, with which view / static table / script, and the
// fingerprint of each object its images come from. The final export checks it and never writes an incomplete table.

static nlohmann::json ReadRegister()
{
   try
   {
      std::ifstream f(s_folder / "registro.json");
      if (f)
         return nlohmann::json::parse(f);
   }
   catch (const std::exception& e)
   {
      PLOGE << "Export2D: registro.json not readable: " << e.what();
   }
   return nlohmann::json::object();
}

static void UpdateRegister()
{
   nlohmann::json reg = ReadRegister();
   reg["formato_versione"] = 1;
   if (const PinTable* const t = DesignTable())
      reg["tavolo"] = PathToUTF8(std::filesystem::path(t->m_filename).filename());
   char date[32];
   const time_t now = time(nullptr);
   strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", localtime(&now));
   auto section = [&](const string& passo) -> nlohmann::json&
   {
      nlohmann::json& sec = reg["passi"][passo];
      sec = nlohmann::json::object();
      sec["data"] = date;
      sec["impronta_visuale"] = s_visualeId;
      sec["impronta_fondo"] = s_fondoId;
      sec["impronta_script"] = ScriptFingerprint();
      sec["oggetti"] = nlohmann::json::object();
      sec["file"] = passo == "fondo" ? "fondo.json"s : "sprite_" + passo + ".json";
      return sec;
   };
   auto add = [](nlohmann::json& sec, const string& name) { sec["oggetti"][name] = PartFingerprint(name); };
   if (Passo("fondo"))
   {
      nlohmann::json& sec = section("fondo");
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetItemType() != eItemTimer && !IsSessionObject(part))
            add(sec, part->GetName());
   }
   if (s_sphase == SPhase::Done)
      for (const auto& [passo, json] : s_spritesJson)
      {
         nlohmann::json& sec = section(passo);
         for (const SpriteJob& job : s_jobs)
            if (PassoDi(job.kind) == passo && job.step >= 0)
            {
               if (job.kind == "flipper" || job.kind == "luce" || IsMover(job.kind) || IsRegistroKind(job.kind))
                  add(sec, job.name);
               if (job.kind == "flipper" || job.kind == "riposo" || IsMover(job.kind) || IsRegistroKind(job.kind)) // decorations moved with a flipper / parts of the rest layer / registry poses
                  for (const IEditable* part : s_groups[job.group].drawn)
                     add(sec, part->GetName());
            }
      }
   std::ofstream f(s_folder / "registro.json", std::ios::trunc);
   f << reg.dump(2) << "\n";
   PLOGI << "Export2D: asset register updated (step " << s_passo << ")";
}

// Step 'esporta': compares the register with the table as it is now. Writes controllo.json (ok, steps to redo, reasons)
static bool CheckRegister()
{
   const nlohmann::json reg = ReadRegister();
   std::set<string> redo;
   nlohmann::json reasons = nlohmann::json::array();
   auto why = [&](const string& passo, const string& msg)
   {
      redo.insert(passo);
      reasons.push_back(passo + ": " + msg);
   };
   const string script = ScriptFingerprint();
   const bool hasSteps = reg.contains("passi") && reg["passi"].is_object();
   for (const char* const pc : PASSI)
   {
      const string passo = pc;
      if (!hasSteps || !reg["passi"].contains(passo))
      {
         why(passo, "mai fatto");
         continue;
      }
      const nlohmann::json& sec = reg["passi"][passo];
      if (sec.value("impronta_visuale", ""s) != s_visualeId)
         why(passo, "visuale cambiata");
      if (sec.value("impronta_fondo", ""s) != s_fondoId)
         why(passo, passo == "fondo" ? "tavolo fisso cambiato"s : "fatto con un fondo diverso da quello di adesso"s);
      if ((passo == "palette" || passo == "luci") && sec.value("impronta_script", ""s) != script)
         why(passo, "script cambiato");
      if (sec.contains("oggetti"))
         for (const auto& [name, fp] : sec["oggetti"].items())
         {
            const string cur = PartFingerprint(name);
            if (cur != fp.get<string>())
               why(passo, (cur.empty() ? "tolto: "s : "cambiato: "s) + name);
         }
      // Files
      const std::filesystem::path list = s_folder / sec.value("file", ""s);
      if (!std::filesystem::exists(list))
      {
         why(passo, "file mancante: " + sec.value("file", ""s));
         continue;
      }
      if (passo == "fondo")
      {
         for (const char* const f : { "fondo_colore.bin", "fondo_profondita.bin" })
            if (!std::filesystem::exists(s_folder / f))
               why(passo, "file mancante: "s + f);
         continue;
      }
      try
      {
         std::ifstream f(list);
         const nlohmann::json j = nlohmann::json::parse(f);
         for (const auto& e : j["sprite"])
            if (const string file = e.value("file", ""s); !file.empty() && !std::filesystem::exists(s_folder / file))
               why(passo, "file mancante: " + file);
      }
      catch (const std::exception&)
      {
         why(passo, "elenco non leggibile: " + sec.value("file", ""s));
      }
   }
   // Objects added to the table after the steps
   if (hasSteps && reg["passi"].contains("fondo") && reg["passi"]["fondo"].contains("oggetti"))
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (const string name = part->GetName(); part->GetItemType() != eItemTimer && !IsSessionObject(part) && !reg["passi"]["fondo"]["oggetti"].contains(name))
         {
            why("fondo", "nuovo: " + name);
            const ItemTypeEnum t = part->GetItemType();
            why(t == eItemFlipper ? "palette"s : t == eItemLight ? "luci"s : "pezzi"s, "nuovo: " + name);
         }
   nlohmann::json out;
   out["ok"] = redo.empty();
   out["da_rifare"] = nlohmann::json::array();
   for (const char* const pc : PASSI)
      if (redo.count(pc))
         out["da_rifare"].push_back(pc);
   out["motivi"] = reasons;
   std::ofstream f(s_folder / "controllo.json", std::ios::trunc);
   f << out.dump(2) << "\n";
   for (const auto& r : reasons)
      PLOGI << "Export2D: da rifare, " << r.get<string>();
   PLOGI << "Export2D: check " << (redo.empty() ? "OK, everything up to date" : "FAILED, steps to redo listed in controllo.json");
   return redo.empty();
}

// ---------------------------------------------------------------------------------------------------------------------
// Final export (step 'esporta', only after a successful check): writes the folder read by the 2D runtime (Play2D) from
// the baked steps, without baking anything again. Same result as the first prototype script cuoci_2d.py.

static std::filesystem::path FinalFolder()
{
   return Export2DGroups::FinalFolder(DesignTable()->m_filename);
}

static bool ReadBinary(const std::filesystem::path& p, std::vector<uint8_t>& out, size_t expected)
{
   std::ifstream f(p, std::ios::binary | std::ios::ate);
   if (!f)
      return false;
   const size_t n = (size_t)f.tellg();
   if (n != expected)
      return false;
   out.resize(n);
   f.seekg(0);
   f.read(reinterpret_cast<char*>(out.data()), (std::streamsize)n);
   return (bool)f;
}

// Linear HDR color -> 8 bits, with the tonemapper and the exposure of the table (as the 3D game) and the picture
// settings of the final export (file regolazioni_2d.json in the work folder, written with the defaults the first time):
// brightness (an extra multiplier on the exposure of the table), contrast, saturation and the tonemapper ('tavolo' =
// the one of the table, or one of reinhard/agx/filmic/neutral to force a curve). The baked colors are linear HDR
// without exposure and without tonemap, so both are applied here, like the tonemap pass of VPX.
// Only the final step uses them: changing them redoes the export only (a few seconds), not the baking steps
struct PictureSettings
{
   float luminosita = 1.f, contrasto = 1.f, saturazione = 1.f;
   float esposizione = 1.f; // camera exposure of the table (Renderer::m_exposure)
   int mapper = TM_AGX;     // ToneMapper (renderer/typedefs3D.h) used for the export
};
static PictureSettings s_pic;

// Name of a ToneMapper (values of the json file and of the log)
static const char* TonemapName(const int mapper)
{
   switch (mapper)
   {
   case TM_REINHARD: return "reinhard";
   case TM_AGX: return "agx";
   case TM_FILMIC: return "filmic";
   case TM_NEUTRAL: return "neutral";
   default: return "unknown";
   }
}

// ToneMapper value -> one the 2D export implements. Anything else (e.g. TM_WCG_SPLINE = 256, HDR only) falls back to
// AgX with a warning, as GetValidToneMapper does for the ones the table can not select (renderer/typedefs3D.h:66)
static int ValidToneMapper(const int value)
{
   if (value >= TM_REINHARD && value <= TM_NEUTRAL)
      return value;
   PLOGE << "Export2D: tonemapper " << value << " is not supported by the 2D export, AgX used";
   return TM_AGX;
}

static void LoadPictureSettings()
{
   s_pic = PictureSettings();
   // Tonemapper and exposure of the table, exactly the ones the 3D game uses (Renderer::ApplyTableSettings, see
   // src/renderer/Renderer.cpp:283-290: table settings plus the [TableOverride] of the ini)
   int tableMapper = TM_AGX;
   if (g_pplayer && g_pplayer->m_renderer)
   {
      tableMapper = (int)g_pplayer->m_renderer->m_toneMapper;
      s_pic.esposizione = std::clamp(g_pplayer->m_renderer->m_exposure, 0.f, 8.f);
   }
   else
      PLOGE << "Export2D: renderer not available: table tonemapper and exposure unknown (AgX, exposure 1)";
   PLOGI << "Export2D: table tonemapper " << tableMapper << " exposure " << s_pic.esposizione;
   const std::filesystem::path file = s_folder / "regolazioni_2d.json";
   try
   {
      std::ifstream f(file);
      if (f)
      {
         const nlohmann::json j = nlohmann::json::parse(f);
         s_pic.luminosita = std::clamp(j.value("luminosita", 1.f), 0.1f, 8.f);
         s_pic.contrasto = std::clamp(j.value("contrasto", 1.f), 0.2f, 3.f);
         s_pic.saturazione = std::clamp(j.value("saturazione", 1.f), 0.f, 3.f);
         string tm = j.value("tonemap", "tavolo"s);
         // Files of the older editor carry its automatic default "agx" with nothing else touched: they meant "the
         // defaults", that now are the tonemapper of the table
         if (tm == "agx" && s_pic.luminosita == 1.f && s_pic.contrasto == 1.f && s_pic.saturazione == 1.f)
            tm = "tavolo";
         if (tm == "tavolo")
            s_pic.mapper = ValidToneMapper(tableMapper);
         else if (tm == "reinhard")
            s_pic.mapper = TM_REINHARD;
         else if (tm == "agx")
            s_pic.mapper = TM_AGX;
         else if (tm == "filmic")
            s_pic.mapper = TM_FILMIC;
         else if (tm == "neutral")
            s_pic.mapper = TM_NEUTRAL;
         else
         {
            PLOGE << "Export2D: unknown tonemap '" << tm << "' in regolazioni_2d.json, AgX used";
            s_pic.mapper = TM_AGX;
         }
         PLOGI << "Export2D: picture settings brightness " << s_pic.luminosita << " contrast " << s_pic.contrasto << " saturation " << s_pic.saturazione << " tonemap " << tm << " ("
               << TonemapName(s_pic.mapper) << ") exposure " << s_pic.esposizione;
         return;
      }
   }
   catch (const std::exception&)
   {
      PLOGE << "Export2D: regolazioni_2d.json not readable, defaults used";
      s_pic.mapper = ValidToneMapper(tableMapper);
      return;
   }
   s_pic.mapper = ValidToneMapper(tableMapper);
   PLOGI << "Export2D: picture settings file written with the defaults (tonemap tavolo, " << TonemapName(s_pic.mapper) << ")";
   std::ofstream f(file, std::ios::trunc);
   f << "{\n  \"luminosita\": 1.0,\n  \"contrasto\": 1.0,\n  \"saturazione\": 1.0,\n  \"tonemap\": \"tavolo\"\n}\n";
}

// AgX tonemapper of VPX (shaders/bgfx/fs_pp_tonemap.sc, allenwp curve with the parameters of PrecompAgXTonemap)
static void AgX(const float* in, float* out)
{
   static const float inset[3][3] = { { 0.544814746488245f, 0.140416948464053f, 0.0888104196149096f }, { 0.373787398372697f, 0.754137554567394f, 0.178871756420858f },
      { 0.0813978551390581f, 0.105445496968552f, 0.732317823964232f } };
   static const float outset[3][3] = { { 1.96488741169489f, -0.299313364904742f, -0.164352742528393f }, { -0.855988495690215f, 1.32639796461980f, -0.238183969428088f },
      { -0.108898916004672f, -0.0270845997150571f, 1.40253671195648f } };
   static float prm[4];
   static bool init = false;
   if (!init)
   {
      PrecompAgXTonemap(prm);
      init = true;
   }
   const float cross = 0.18f, shoulderMax = 1.f - cross;
   float c[3], t[3];
   for (int k = 0; k < 3; k++)
      c[k] = std::max(in[k], 0.f);
   for (int j = 0; j < 3; j++) // row vector times matrix (mul(color, M) in the shader)
      t[j] = c[0] * inset[0][j] + c[1] * inset[1][j] + c[2] * inset[2][j];
   for (float& x : t)
   {
      if (x >= cross)
      {
         const float sl = prm[2] * (x - cross);
         x = sl * (1.f + (x - cross) / prm[3]) / (1.f + sl / shoulderMax) + cross;
      }
      else
      {
         const float p = std::pow(x, prm[0]);
         x = p / (p + prm[1]);
      }
      x = std::min(x, 1.f);
   }
   for (int j = 0; j < 3; j++)
      out[j] = t[0] * outset[0][j] + t[1] * outset[1][j] + t[2] * outset[2][j];
}

// Reinhard tonemapper of VPX: src/shaders/bgfx/fs_pp_tonemap.sc:88-93 (BURN_HIGHLIGHTS = 0.25, common.sh:257),
// input linear sRGB, output linear sRGB (TM_OUT_LINEAR, fs_pp_tonemap.sc:48-53)
static void Reinhard(const float* in, float* out)
{
   constexpr float burnHighlights = 0.25f; // BURN_HIGHLIGHTS (common.sh:257)
   const float l = std::min(in[0] * 0.176204f + in[1] * 0.812985f + in[2] * 0.0108109f, 1000.f); // Y row of CIE RGB to XYZ, MAX_BURST = 1000
   const float k = (l * burnHighlights + 1.f) / (l + 1.f);
   for (int k3 = 0; k3 < 3; k3++)
      out[k3] = in[k3] * k;
}

// Filmic tonemapper of VPX: src/shaders/bgfx/fs_pp_tonemap.sc:130-165 (John Hable curve). The output is already gamma
// encoded (TM_OUT_GAMMA, fs_pp_tonemap.sc:49-53), the linear to sRGB conversion must NOT be applied again
static void Filmic(const float* in, float* out)
{
   for (int k = 0; k < 3; k++)
   {
      const float c = std::min(in[k], 1000.f);          // min(color, MAX_BURST), fs_pp_tonemap.sc:133
      const float x = std::max(0.f, c - 0.004f);        // fs_pp_tonemap.sc:137
      out[k] = (x * (6.2f * x + 0.5f)) / (x * (6.2f * x + 1.7f) + 0.06f); // fs_pp_tonemap.sc:138
   }
}

// Neutral tonemapper of VPX: PBRNeutralToneMapping, src/shaders/bgfx/fs_pp_tonemap.sc:172-191. Input and output are
// linear sRGB: VPX then applies saturate + FBGamma22 (plain 2.2 gamma, not sRGB), see fs_pp_tonemap.sc:569-570
static void Neutral(const float* in, float* out)
{
   constexpr float startCompression = 0.8f - 0.04f;
   constexpr float desaturation = 0.15f;
   float c[3] = { in[0], in[1], in[2] };
   const float x = std::min(c[0], std::min(c[1], c[2]));
   const float offset = x < 0.08f ? x - 6.25f * (x * x) : 0.04f;
   for (float& v : c)
      v -= offset;
   const float peak = std::max(c[0], std::max(c[1], c[2]));
   if (peak < startCompression)
   {
      for (int k = 0; k < 3; k++)
         out[k] = c[k];
      return;
   }
   const float d = 1.f - startCompression;
   const float newPeak = 1.f - (d * d) / (peak + (d - startCompression));
   const float inv_g = desaturation * (peak - newPeak) + 1.f;
   const float w = newPeak / (inv_g * peak);
   const float n = newPeak - newPeak / inv_g;
   for (int k = 0; k < 3; k++)
      out[k] = n + c[k] * w;
}

// Linear HDR color -> 8 bits: exposure of the table (times the brightness of the picture settings), the tonemapper as
// in the tonemap pass of VPX (result *= exposure before the curve), then contrast and saturation in display space
static void Tonemap(const float* c, uint8_t* o)
{
   float v[3];
   const float e = s_pic.esposizione * s_pic.luminosita; // exposure, fs_pp_tonemap.sc:452, then the extra brightness of the 2D settings
   const float in[3] = { c[0] * e, c[1] * e, c[2] * e };
   switch (s_pic.mapper)
   {
   case TM_REINHARD:
      Reinhard(in, v);
      for (float& x : v) // linear to sRGB (saturate then FBGamma, fs_pp_tonemap.sc:559-572)
      {
         x = std::clamp(x, 0.f, 1.f);
         x = x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1.f / 2.4f) - 0.055f;
      }
      break;
   case TM_FILMIC:
      Filmic(in, v);
      for (float& x : v)
         x = std::clamp(x, 0.f, 1.f); // already gamma encoded
      break;
   case TM_NEUTRAL:
      Neutral(in, v);
      for (float& x : v)
      {
         x = std::clamp(x, 0.f, 1.f);
         x = std::pow(x, 1.f / 2.2f); // FBGamma22 (common.sh:370), not sRGB
      }
      break;
   default: // TM_AGX
      AgX(in, v);
      for (float& x : v)
      {
         x = std::clamp(x, 0.f, 1.f);
         x = x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1.f / 2.4f) - 0.055f;
      }
      break;
   }
   if (s_pic.saturazione != 1.f)
   {
      const float l = 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
      for (float& x : v)
         x = l + (x - l) * s_pic.saturazione;
   }
   for (int k = 0; k < 3; k++)
   {
      const float x = (v[k] - 0.5f) * s_pic.contrasto + 0.5f;
      o[k] = (uint8_t)std::clamp(x * 255.f + 0.5f, 0.f, 255.f);
   }
}

// ---------------------------------------------------------------------------------------------------------------
// Bloom of VPX in the 2D baking (R16G, 2026-12-06). The 3D game adds the bloom of the frame before the exposure and the
// tonemapper (fs_pp_tonemap.sc:448-450); the 2D player has nothing, and the decision is to compute it HERE, once, so the
// 2D game never pays for it (it must run on a Raspberry). The steps are the ones of RenderView::UpdateBloom
// (src/renderer/RenderView.cpp:1263-1299):
//  - buffer at 1/4 of the RENDER size of the view WITHOUT supersampling (RenderView.cpp:212-214: max(1, renderWidth / 4)
//    x max(1, renderHeight / 4)). The baked image is the render buffer, supersampling (AAFactor) included: for MIB redmi
//    the view is 486x1080 (impostazioni_export/editor_dallalto_redmi.ini), AAFactor 2, the baked image 972x2160 and the
//    bloom buffer 121x270, i.e. 8.03 baked pixels per bloom texel per axis;
//  - Bloom Cut Off (fs_pp_bloom.sc:34-50 and :65-71): average of 4 bilinear taps shifted by ONE texel of the baked image,
//    FBToneMap (common.sh:384-388, no clamp), the cutoff (Threshold 2.5, SoftThreshold 1), times m_bloom_strength;
//  - gaussian blur with the exact 39 kernel of fs_pp_blur.sc (BLUR_39: 10 offsets, NO center tap, offsets not whole
//    texels so the GPU samples bilinear) horizontal then vertical;
//  - growth back to the baked resolution, bilinear (the tonemap pass samples the bloom buffer with the linear filter).
// All of it only when the bloom is on for the table (RenderView.cpp:1364: strength > 0 and not forced off).
static void FBToneMapVpx(const float* const c, float* const o)
{
   constexpr float BURN_HIGHLIGHTS = 0.25f; // common.sh:257
   const float l = c[0] * 0.176204f + c[1] * 0.812985f + c[2] * 0.0108109f; // common.sh:386 (FBToneMap has no MAX_BURST clamp)
   const float k = (l * BURN_HIGHLIGHTS + 1.f) / (l + 1.f);
   for (int i = 0; i < 3; i++)
      o[i] = c[i] * k;
}

static void BloomCutoffVpx(const float* const c, float* const o)
{
   constexpr float Threshold = 2.5f, SoftThreshold = 1.f; // fs_pp_bloom.sc:37-38
   constexpr float Knee = Threshold * SoftThreshold;
   const float brightness = std::max(c[0], std::max(c[1], c[2]));                  // fs_pp_bloom.sc:41
   float soft = std::clamp(brightness - (Threshold - Knee), 0.f, 2.f * Knee);      // fs_pp_bloom.sc:42-44
   soft *= soft * (1.f / (4.f * Knee + 0.00001f));                                 // fs_pp_bloom.sc:45
   const float contribution = std::max(soft, brightness - Threshold) / std::max(brightness, 0.00001f); // fs_pp_bloom.sc:46
   for (int i = 0; i < 3; i++)
      o[i] = c[i] * contribution; // fs_pp_bloom.sc:47
}

// Bilinear sample of a 3 channel float image: x and y are pixels, the center of the pixel (i, j) is (i + 0.5, j + 0.5),
// the edges are clamped (the bloom buffer is sampled SF_BILINEAR with SA_CLAMP)
static void BloomSample(const float* const src, const int w, const int h, const float x, const float y, float* const o)
{
   const float fx0 = x - 0.5f, fy0 = y - 0.5f;
   const int ix = (int)std::floor(fx0), iy = (int)std::floor(fy0);
   const float fx = fx0 - (float)ix, fy = fy0 - (float)iy;
   const int xa = std::clamp(ix, 0, w - 1), xb = std::clamp(ix + 1, 0, w - 1);
   const int ya = std::clamp(iy, 0, h - 1), yb = std::clamp(iy + 1, 0, h - 1);
   for (int k = 0; k < 3; k++)
   {
      const float a = src[((size_t)ya * w + xa) * 3 + k], b = src[((size_t)ya * w + xb) * 3 + k];
      const float c = src[((size_t)yb * w + xa) * 3 + k], d = src[((size_t)yb * w + xb) * 3 + k];
      const float top = a + (b - a) * fx, bot = c + (d - c) * fx;
      o[k] = top + (bot - top) * fy;
   }
}

// Maximum reach of the 39 kernel, in texels of the bloom buffer (last offset of fs_pp_blur.sc BLUR_39): a light cannot
// spread further than this from its own pixels, so the halo of a light lies inside this many bloom texels
static constexpr float BLOOM_REACH = 18.26884f;

// Bloom of a linear HDR image (w x h, rows from the top), as VPX computes it for the whole frame. fpX, fpY = baked pixels
// per texel of the bloom buffer (4 * AAFactor). The image may be a rectangle cut around a light: it then gets its own part
// of the bloom buffer (same texel size in baked pixels), and the caller must leave a border wider than the halo so that the
// clamping at its edges touches only pixels whose bloom is below one level. out (same size as the image) already holds the
// bloom times the strength of the table.
static void BloomVPX(const float* const src, const int w, const int h, const float fpX, const float fpY, const float strength, std::vector<float>& out)
{
   out.assign((size_t)w * h * 3, 0.f);
   if (w <= 0 || h <= 0 || !(strength > 0.f) || !(fpX > 0.f) || !(fpY > 0.f))
      return;
   const int bw = std::max(1, (int)std::lround((double)w / (double)fpX)), bh = std::max(1, (int)std::lround((double)h / (double)fpY));
   // 1) Bloom Cut Off: 4 taps at one texel of the baked image, then FBToneMap, the cutoff and the strength
   std::vector<float> bloom((size_t)bw * bh * 3);
   for (int y = 0; y < bh; y++)
      for (int x = 0; x < bw; x++)
      {
         const float px = ((float)x + 0.5f) * (float)w / (float)bw; // center of the bloom texel, in baked pixels
         const float py = ((float)y + 0.5f) * (float)h / (float)bh;
         float sum[3] = { 0.f, 0.f, 0.f }, t[3];
         for (int sx = -1; sx <= 1; sx += 2) // (v - wh), (v + wh), (v + (wx, -wy)), (v + (-wx, wy)): the 4 corners
            for (int sy = -1; sy <= 1; sy += 2)
            {
               BloomSample(src, w, h, px + (float)sx, py + (float)sy, t);
               for (int k = 0; k < 3; k++)
                  sum[k] += t[k];
            }
         for (int k = 0; k < 3; k++)
            sum[k] *= 0.25f;
         float tm[3], cut[3];
         FBToneMapVpx(sum, tm);
         BloomCutoffVpx(tm, cut);
         for (int k = 0; k < 3; k++)
            bloom[((size_t)y * bw + x) * 3 + k] = std::max(0.f, cut[k]) * strength; // fs_pp_bloom.sc:47-48 (gl_FragColor)
      }
   // 2) gaussian blur: the exact kernel of fs_pp_blur.sc BLUR_39 (no center tap, both sides of every offset)
   static constexpr float OFF[10] = { 0.66063f, 2.46625f, 4.43946f, 6.41301f, 8.38706f, 10.36173f, 12.33715f, 14.31341f, 16.29062f, 18.26884f };
   static constexpr float WGT[10] = { 0.13669f, 0.15600f, 0.10738f, 0.05971f, 0.02682f, 0.00973f, 0.00285f, 0.00067f, 0.00013f, 0.00002f };
   std::vector<float> tmp((size_t)bw * bh * 3), blur((size_t)bw * bh * 3);
   for (int pass = 0; pass < 2; pass++) // 0 = horizontal (into tmp), 1 = vertical (into blur), as DrawGaussianBlur
   {
      const float* const from = pass == 0 ? bloom.data() : tmp.data();
      float* const to = pass == 0 ? tmp.data() : blur.data();
      for (int y = 0; y < bh; y++)
         for (int x = 0; x < bw; x++)
         {
            float acc[3] = { 0.f, 0.f, 0.f }, a[3], b[3];
            for (int i = 0; i < 10; i++)
            {
               const float ox = pass == 0 ? OFF[i] : 0.f, oy = pass == 0 ? 0.f : OFF[i];
               BloomSample(from, bw, bh, (float)x + 0.5f + ox, (float)y + 0.5f + oy, a);
               BloomSample(from, bw, bh, (float)x + 0.5f - ox, (float)y + 0.5f - oy, b);
               for (int k = 0; k < 3; k++)
                  acc[k] += (a[k] + b[k]) * WGT[i];
            }
            memcpy(&to[((size_t)y * bw + x) * 3], acc, sizeof(acc));
         }
   }
   // 3) back to the baked resolution, bilinear as the tonemap pass does (texStereoNoLod(tex_bloom, v_texcoord0))
   for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++)
         BloomSample(blur.data(), bw, bh, ((float)x + 0.5f) * (float)bw / (float)w, ((float)y + 0.5f) * (float)bh / (float)h,
            &out[((size_t)y * w + x) * 3]);
}

// Bloom of the playfield view of the table, in one place: the 3D game blooms only when the strength is > 0 and the bloom is
// not forced off (RenderView.cpp:1364), with a buffer at 1/4 of the render size WITHOUT supersampling (RenderView.cpp:212-214).
// The bake and the 8 bit copies of the photo test (R17I) ask these same numbers, so the two are tonemapped in the same way.
struct BloomPar
{
   bool active = false;
   float fpX = 8.f, fpY = 8.f; // baked pixels per texel of the bloom buffer
   float strength = 0.f;       // bloom strength of the table
   int bw = 0, bh = 0;         // bloom buffer of the playfield view
};

static BloomPar BloomParams(const int W, const int H, const bool logIt)
{
   BloomPar p;
   p.strength = g_pplayer && g_pplayer->m_ptable ? g_pplayer->m_ptable->m_bloom_strength : 0.f;
   const bool forcedOff = !g_pplayer || !g_pplayer->m_renderer || g_pplayer->m_renderer->m_bloomOff;
   p.active = !forcedOff && p.strength > 0.f;
   if (!p.active)
   {
      if (logIt)
         PLOGI << "Export2D: bloom off (" << (forcedOff ? "forced off or renderer unknown" : "strength 0 in the table") << ')';
      return p;
   }
   int rw = 0, rh = 0;
   if (g_pplayer->m_renderer->GetPrimaryView())
      g_pplayer->m_renderer->GetPrimaryView()->GetRenderSize(rw, rh);
   if (rw > 0 && rh > 0 && rw <= W && rh <= H)
   {
      p.bw = std::max(1, rw / 4);
      p.bh = std::max(1, rh / 4);
   }
   else
   {
      if (logIt)
         PLOGW << "Export2D: render size of the playfield view unknown (" << rw << 'x' << rh << "), bloom buffer 1/4 of the baked image (no supersampling known)";
      p.bw = std::max(1, W / 4);
      p.bh = std::max(1, H / 4);
   }
   p.fpX = (float)W / (float)p.bw;
   p.fpY = (float)H / (float)p.bh;
   if (logIt)
   {
      PLOGI << "Export2D: bloom strength " << p.strength << ", buffer 1/4, kernel 39";
      PLOGI << "Export2D: bloom buffer " << p.bw << 'x' << p.bh << " for a baked image of " << W << 'x' << H << " (" << p.fpX << 'x' << p.fpY
            << " baked pixels per bloom texel), halo up to " << (int)std::ceil(BLOOM_REACH * std::max(p.fpX, p.fpY)) << " px";
   }
   return p;
}

// Color sample for the editor panel (see Export2D.h): read in the editor process, it does not need an export running
bool LoadColorSample(const std::filesystem::path& workFolder, int maxSide, std::vector<float>& rgb, int& width, int& height)
{
   rgb.clear();
   width = height = 0;
   try
   {
      std::ifstream jf(workFolder / "fondo.json");
      if (!jf)
         return false;
      const nlohmann::json j = nlohmann::json::parse(jf);
      const int w = j.value("larghezza", 0), h = j.value("altezza", 0);
      const string fmt = j.value("formato_colore", ""s);
      const bool bottomUp = j.value("origine_y", "alto"s) == "basso";
      const size_t bpp = fmt == "RGBA16F" ? 8 : fmt == "RGBA32F" ? 16 : (fmt == "RGBA8" || fmt == "BGRA8") ? 4 : 0;
      if (w <= 0 || h <= 0 || bpp == 0)
         return false;
      std::ifstream bf(workFolder / "fondo_colore.bin", std::ios::binary);
      std::vector<uint8_t> data((size_t)w * h * bpp);
      if (!bf.read(reinterpret_cast<char*>(data.data()), (std::streamsize)data.size()))
         return false;
      const float k = std::min(1.f, (float)maxSide / (float)std::max(w, h));
      width = std::max(1, (int)((float)w * k));
      height = std::max(1, (int)((float)h * k));
      rgb.resize((size_t)width * height * 3);
      for (int y = 0; y < height; y++)
         for (int x = 0; x < width; x++)
         {
            // Box average of the source pixels under this one
            const int sx0 = x * w / width, sx1 = std::max(sx0 + 1, (x + 1) * w / width);
            const int sy0 = y * h / height, sy1 = std::max(sy0 + 1, (y + 1) * h / height);
            float c[3] = { 0.f, 0.f, 0.f };
            int n = 0;
            for (int sy = sy0; sy < sy1; sy += std::max(1, (sy1 - sy0) / 4))
               for (int sx = sx0; sx < sx1; sx += std::max(1, (sx1 - sx0) / 4))
               {
                  const int row = bottomUp ? h - 1 - sy : sy;
                  const uint8_t* px = data.data() + ((size_t)row * w + sx) * bpp;
                  for (int i = 0; i < 3; i++)
                  {
                     float v;
                     if (bpp == 8)
                        v = HalfToFloat(reinterpret_cast<const uint16_t*>(px)[i]);
                     else if (bpp == 16)
                        v = reinterpret_cast<const float*>(px)[i];
                     else
                     {
                        const float s8 = (float)px[fmt == "BGRA8" ? 2 - i : i] / 255.f; // 8 bits: sRGB, back to linear
                        v = s8 <= 0.04045f ? s8 / 12.92f : std::pow((s8 + 0.055f) / 1.055f, 2.4f);
                     }
                     c[i] += v;
                  }
                  n++;
               }
            for (int i = 0; i < 3; i++)
               rgb[((size_t)y * width + x) * 3 + i] = c[i] / (float)std::max(1, n);
         }
      return true;
   }
   catch (const std::exception&)
   {
      rgb.clear();
      width = height = 0;
      return false;
   }
}

void TonemapColorSample(const std::vector<float>& rgb, float brightness, float contrast, float saturation, std::vector<uint8_t>& rgba)
{
   const PictureSettings keep = s_pic;
   s_pic.luminosita = std::clamp(brightness, 0.1f, 8.f);
   s_pic.contrasto = std::clamp(contrast, 0.2f, 3.f);
   s_pic.saturazione = std::clamp(saturation, 0.f, 3.f);
   s_pic.mapper = TM_AGX; // no table behind the editor panel preview: it keeps AgX (see the report of R16F)
   s_pic.esposizione = 1.f;
   const size_t n = rgb.size() / 3;
   rgba.resize(n * 4);
   for (size_t i = 0; i < n; i++)
   {
      Tonemap(&rgb[i * 3], &rgba[i * 4]);
      rgba[i * 4 + 3] = 255;
   }
   s_pic = keep;
}

// 4x4 inverse (row major), Gauss-Jordan with partial pivoting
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
      if (fabs(a[piv][c]) < 1e-30)
         return false;
      if (piv != c)
         for (int j = 0; j < 8; j++)
            std::swap(a[c][j], a[piv][j]);
      const double d = a[c][c];
      for (int j = 0; j < 8; j++)
         a[c][j] /= d;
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

// R16Z_4 (07/12/2026): least squares fit of the affine map texel (u,v) -> baked pixel (x,y) on the four corners of a flasher. The uv of
// a flasher is a linear function of its own points, so this is the map the GPU applies to its image: the veil then lands exactly where
// the flasher draws. m = {a, b, c, A, B, C} with x = a u + b v + c and y = A u + B v + C (same formula as the game uses).
static bool FitAffinePix(const double* const X, const double* const Y, const Vertex3D_NoTex2* const q, double (&m)[6])
{
   double Suu = 0, Suv = 0, Svv = 0, Su = 0, Sv = 0, Sux = 0, Svx = 0, Sx = 0, Suy = 0, Svy = 0, Sy = 0;
   for (int k = 0; k < 4; k++)
   {
      const double u = q[k].tu, v = q[k].tv;
      Suu += u * u;
      Suv += u * v;
      Svv += v * v;
      Su += u;
      Sv += v;
      Sux += u * X[k];
      Svx += v * X[k];
      Sx += X[k];
      Suy += u * Y[k];
      Svy += v * Y[k];
      Sy += Y[k];
   }
   auto det3 = [](const double* const a) {
      return a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) + a[2] * (a[3] * a[7] - a[4] * a[6]);
   };
   const double M[9] = { Suu, Suv, Su, Suv, Svv, Sv, Su, Sv, 4.0 };
   const double d = det3(M);
   if (fabs(d) < 1e-9)
      return false;
   const double Cx0[9] = { Sux, Suv, Su, Svx, Svv, Sv, Sx, Sv, 4.0 };
   const double Cx1[9] = { Suu, Sux, Su, Suv, Svx, Sv, Su, Sx, 4.0 };
   const double Cx2[9] = { Suu, Suv, Sux, Suv, Svv, Svx, Su, Sv, Sx };
   const double Cy0[9] = { Suy, Suv, Su, Svy, Svv, Sv, Sy, Sv, 4.0 };
   const double Cy1[9] = { Suu, Suy, Su, Suv, Svy, Sv, Su, Sy, 4.0 };
   const double Cy2[9] = { Suu, Suv, Suy, Suv, Svv, Svy, Su, Sv, Sy };
   m[0] = det3(Cx0) / d;
   m[1] = det3(Cx1) / d;
   m[2] = det3(Cx2) / d;
   m[3] = det3(Cy0) / d;
   m[4] = det3(Cy1) / d;
   m[5] = det3(Cy2) / d;
   return true;
}

static bool SavePng(const std::filesystem::path& p, int w, int h, const uint8_t* rgba)
{
   auto tex = BaseTexture::Create(w, h, BaseTexture::SRGBA);
   if (!tex)
      return false;
   memcpy(tex->data(), rgba, (size_t)w * h * 4);
   return tex->Save(p);
}

// Baked ball image complete (round and as big as the largest one): the others were partly covered when baked
static bool BallFrameWhole(const nlohmann::json& list, int w, int h)
{
   int maxSide = 0;
   for (const auto& e : list["sprite"])
      if (e.value("tipo", ""s) == "palla")
         maxSide = std::max(maxSide, std::max(e.value("w", 0), e.value("h", 0)));
   const float aspect = (float)w / (float)std::max(h, 1);
   return 0.9f < aspect && aspect < 1.1f && (float)std::min(w, h) >= 0.85f * (float)maxSide;
}


// ---------------------------------------------------------------------------------------------------------------------
// Package manifest (pacchetto.json, 2026-11-29, Pinball Editor 2D BAKE_PACKAGE_FORMAT.md version 1): size and SHA-256 of
// every file of the final folder, so the plugin checks the bake before importing it. SHA-256 written here from the
// FIPS 180-4 description (no library needed).
string Sha256File(const std::filesystem::path& p, uint64_t& size)
{
   static const uint32_t K[64] = { 0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
      0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
      0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351,
      0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3,
      0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
   uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
   auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
   auto block = [&](const uint8_t* b)
   {
      uint32_t w[64];
      for (int i = 0; i < 16; i++)
         w[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 | (uint32_t)b[i * 4 + 2] << 8 | (uint32_t)b[i * 4 + 3];
      for (int i = 16; i < 64; i++)
      {
         const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
         w[i] = w[i - 16] + s0 + w[i - 7] + s1;
      }
      uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
      for (int i = 0; i < 64; i++)
      {
         const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
         const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
         hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
      }
      h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
   };
   std::ifstream in(p, std::ios::binary);
   size = 0;
   std::vector<uint8_t> buf(1 << 20);
   uint8_t rest[128];
   size_t nrest = 0;
   while (in)
   {
      in.read(reinterpret_cast<char*>(buf.data()), (std::streamsize)buf.size());
      const size_t n = (size_t)in.gcount();
      size += n;
      size_t i = 0;
      if (nrest)
      {
         while (nrest < 64 && i < n)
            rest[nrest++] = buf[i++];
         if (nrest == 64)
         {
            block(rest);
            nrest = 0;
         }
      }
      for (; i + 64 <= n; i += 64)
         block(&buf[i]);
      while (i < n)
         rest[nrest++] = buf[i++];
   }
   const uint64_t bits = size * 8;
   rest[nrest++] = 0x80;
   if (nrest > 56)
   {
      while (nrest < 64)
         rest[nrest++] = 0;
      block(rest);
      nrest = 0;
   }
   while (nrest < 56)
      rest[nrest++] = 0;
   for (int k = 7; k >= 0; k--)
      rest[nrest++] = (uint8_t)(bits >> (k * 8));
   block(rest);
   char hex[65];
   for (int i = 0; i < 8; i++)
      snprintf(hex + i * 8, 9, "%08x", h[i]);
   return string(hex, 64);
}

// The table loaded again from its .vpx file (2026-12-06, R16C): a further table object, neither played nor baked, so the
// script running in play and the bake pictures do not change it. This version plays the table directly
// (m_liveBaseTable is null), so DesignTable() is the table in play and cannot serve this purpose: the file is the only
// place where the values written in the table survive the script. Same tolerance as -Convert for the load errors: hash
// or corrupt content errors still keep the loaded table. Returns nullptr when the file cannot be loaded; the caller
// owns the object and must Release() it.
static CComObject<PinTable>* LoadOriginalTable()
{
   const PinTable* const played = g_pplayer->m_ptable;
   const std::filesystem::path source = played->m_liveBaseTable ? played->m_liveBaseTable->m_filename : played->m_filename;
   CComObject<PinTable>* table;
   if (FAILED(CComObject<PinTable>::CreateInstance(&table)) || !table)
      return nullptr;
   table->AddRef();
   VPXFileFeedback feedback;
   const HRESULT hr = table->LoadGameFromFilename(source, feedback);
   if (!(SUCCEEDED(hr) || hr == APPX_E_BLOCK_HASH_INVALID || hr == APPX_E_CORRUPT_CONTENT))
   {
      PLOGW << "Export2D: original table '" << PathToUTF8(source) << "' NOT loaded (error 0x" << std::hex << (unsigned)hr << std::dec << ")";
      table->Release();
      return nullptr;
   }
   return table;
}

// The original table with its collision shapes built, as the player does at load: some script properties of a part are
// read from them (Bumper.CurrentRingOffset, Flipper.CurrentAngle...), so a table only loaded would crash on those. The
// shapes of this table's own parts are built here, so the table in play is not touched. Released before the table.
class OriginalTable
{
public:
   OriginalTable() : m_table(LoadOriginalTable())
   {
      if (m_table)
         m_physics = new PhysicsEngine(m_table);
   }
   ~OriginalTable()
   {
      delete m_physics; // releases the collision shapes of the parts (PhysicRelease)
      if (m_table)
         m_table->Release();
   }
   OriginalTable(const OriginalTable&) = delete;
   OriginalTable& operator=(const OriginalTable&) = delete;
   PinTable* Get() const { return m_table; }
   // 2026-12-18: the flipper collision shape of the original table with this name (nullptr if none)
   const HitFlipper* Flipper(const string& name) const
   {
      if (m_physics)
         for (const HitObject* ho : m_physics->GetHitObjects())
            if (ho && ho->GetType() == eFlipper && static_cast<const HitFlipper*>(ho)->m_flipperMover.m_pflipper->GetName() == name)
               return static_cast<const HitFlipper*>(ho);
      return nullptr;
   }
private:
   CComObject<PinTable>* m_table;
   PhysicsEngine* m_physics = nullptr;
};


// Original table in the open VPX pack format (2026-12-06, "one export, two destinations"): the folder "tavolo/" of the
// package holds the table exactly as the .vpx file stores it (parts, collections, script, sounds, images, materials),
// written by the same VPX pack writer as "-Convert" (PinTable::SaveToJSON). The table is loaded again from its file,
// so neither the script nor the bake changes it. With it the package is complete: the Pinball Editor 2D reads only
// the package (never a separate pack folder) and the 2D player keeps playing the .vpx itself.
static bool WriteTablePack(const std::filesystem::path& out)
{
   const std::filesystem::path dest = out / "tavolo";
   // When the baked table IS the pack in <out>/tavolo (the graphics bake of a group: Export2DGroups::ExportGroup writes
   // the pack of the group there and the bake runs on it), the pack is already there: rewriting it would delete the file
   // the table was loaded from. Keep it as it is.
   if (g_pplayer != nullptr && g_pplayer->m_ptable != nullptr)
   {
      const PinTable* const played = g_pplayer->m_ptable;
      const std::filesystem::path source = played->m_liveBaseTable ? played->m_liveBaseTable->m_filename : played->m_filename;
      std::error_code ec;
      if (!source.empty() && std::filesystem::equivalent(source, dest, ec) && !ec)
      {
         PLOGI << "Export2D: original table pack kept in " << PathToUTF8(dest) << " (it is the table of the bake)";
         return true;
      }
   }
   std::error_code ec;
   std::filesystem::remove_all(dest, ec); // only our own sub folder of the export folder, written again below
   std::filesystem::create_directories(dest, ec);
   CComObject<PinTable>* const table = LoadOriginalTable();
   HRESULT hr = E_FAIL;
   if (table)
   {
      VPXFileFeedback feedback;
      hr = table->SaveToJSON(dest, feedback);
      table->Release();
   }
   const bool ok = table && SUCCEEDED(hr);
   PLOGI << "Export2D: original table pack " << (ok ? "written to " : "NOT written (error) to ") << PathToUTF8(dest);
   return ok;
}

static bool WriteManifest(const std::filesystem::path& out)
{
   // only the table file name, never a path of the PC
   const string originTable = g_pplayer ? PathToUTF8(std::filesystem::path(g_pplayer->m_ptable->m_filename).filename()) : string();
   if (IsGroupBake())
   {
      // The graphics bake of the pack of a group: the manifest keeps the "gruppo" field of the group, written with the
      // pack by Export2DGroups::ExportGroup (same name, original table and parts), and lists the files written now
      Export2DGroups::GroupInfo group;
      if (!Export2DGroups::ReadGroupInfo(out, group))
      {
         // No manifest of the group in the folder: the group is the table being baked (it holds only the group's parts)
         group.name = GetGroup();
         group.originTable = originTable;
         if (PinTable* const t = DesignTable())
            for (IEditable* const part : Export2DGroups::Parts(t, group.name))
               group.parts.push_back(part->GetName());
      }
      group.withGraphics = true;
      return Export2DGroups::WritePackageManifest(out, group.originTable, &group);
   }
   return Export2DGroups::WritePackageManifest(out, originTable, nullptr);
}

// Table weight summary (PERF-007b, 2026-12-02): same counts and text as the CHECK of the Pinball Editor 2D, see Export2DWeight.h.
// Reads the table (lights, flashers, collision shapes) and the baked parts; the plain logic is in Export2DWeight.h.
static Export2DWeight::Result ComputeWeight(const nlohmann::json& parti, const int W, const int H, const double* const VP, const std::vector<uint8_t>& sopra)
{
   using namespace Export2DWeight;
   const PinTable* const t = g_pplayer->m_ptable;
   Inputs in;
   const double tw = t->m_right - t->m_left, th = t->m_bottom - t->m_top; // VPX units, from the corner (0,0) as the editor does
   in.tableWmm = std::round(tw * MM_PER_UNIT);
   in.tableHmm = std::round(th * MM_PER_UNIT);
   // table corners in the baked picture (row vector convention, as VPX): the rectangle the editor cuts out of fondo.png
   auto px = [&](const double x, const double y, double* o)
   {
      double q[4];
      for (int k = 0; k < 4; k++)
         q[k] = x * VP[k] + y * VP[4 + k] + VP[12 + k];
      o[0] = ((q[0] / q[3]) + 1.0) * 0.5 * W;
      o[1] = (1.0 - (q[1] / q[3])) * 0.5 * H;
   };
   double p00[2], p10[2], p11[2];
   px(0, 0, p00);
   px(tw, 0, p10);
   px(tw, th, p11);
   in.cropW = std::round(p11[0] - p00[0]);
   in.cropH = std::round(p11[1] - p00[1]);
   in.pxPerMm = in.tableWmm > 0.0 ? std::abs(p10[0] - p00[0]) / in.tableWmm : 0.0;
   {
      const int x0 = std::max(0, (int)std::lround(p00[0])), y0 = std::max(0, (int)std::lround(p00[1]));
      const int x1 = std::min(W, x0 + (int)in.cropW), y1 = std::min(H, y0 + (int)in.cropH);
      for (int y = y0; y < y1 && !in.aboveLayerNotEmpty; y++)
         for (int x = x0; x < x1; x++)
            if (sopra[((size_t)y * W + x) * 4 + 3])
            {
               in.aboveLayerNotEmpty = true;
               break;
            }
   }
   for (const HitObject* ho : g_pplayer->m_physics->GetHitObjects())
      if (ho)
         in.hitShapes++;
   auto box = [](const DragPointCurve& c, double& x0, double& y0, double& x1, double& y1)
   {
      x0 = y0 = 1e30;
      x1 = y1 = -1e30;
      bool any = false;
      for (const auto& dp : c.GetPoints())
      {
         const double x = dp->GetX() * MM_PER_UNIT, y = dp->GetY() * MM_PER_UNIT;
         x0 = std::min(x0, x);
         x1 = std::max(x1, x);
         y0 = std::min(y0, y);
         y1 = std::max(y1, y);
         any = true;
      }
      return any;
   };
   for (IEditable* part : t->GetParts())
   {
      if (part->GetItemType() == eItemLight)
      {
         const Light* const l = static_cast<const Light*>(part);
         LightIn li;
         li.name = part->GetName();
         li.visible = l->m_d.m_visible;
         li.onSurface = !l->m_d.m_szSurface.empty();
         li.hasShape = box(l->m_curve, li.x0, li.y0, li.x1, li.y1);
         li.falloffMm = l->m_d.m_falloff * MM_PER_UNIT;
         li.bulb = l->m_d.m_BulbLight;
         li.cx = l->m_d.m_vCenter.x * MM_PER_UNIT;
         li.cy = l->m_d.m_vCenter.y * MM_PER_UNIT;
         in.lights.push_back(li);
      }
      else if (part->GetItemType() == eItemFlasher)
      {
         const Flasher* const f = static_cast<const Flasher*>(part);
         FlasherIn fi;
         fi.name = part->GetName();
         fi.visible = f->m_d.m_isVisible;
         fi.additive = f->m_d.m_addBlend != 0;
         fi.hasImage = !f->m_d.m_szImageA.empty();
         if (fi.hasImage)
            if (const Texture* const img = t->GetImage(f->m_d.m_szImageA))
            {
               fi.imgW = (int)img->m_width;
               fi.imgH = (int)img->m_height;
            }
         double x0, y0, x1, y1;
         if (box(f->m_curve, x0, y0, x1, y1))
         {
            fi.w = x1 - x0;
            fi.h = y1 - y0;
            fi.cx = (x0 + x1) * 0.5;
            fi.cy = (y0 + y1) * 0.5;
         }
         in.flashers.push_back(fi);
      }
   }
   for (const nlohmann::json& p : parti)
   {
      PartIn pi;
      pi.name = p.value("nome", ""s);
      pi.type = p.value("tipo", ""s);
      for (const nlohmann::json& fr : p.value("fotogrammi", nlohmann::json::array()))
         if (fr.value("w", 0) > 0 && fr.value("h", 0) > 0)
            pi.frames.push_back({ fr.value("w", 0), fr.value("h", 0) });
      in.parts.push_back(std::move(pi));
   }
   return Evaluate(in);
}

// Writes peso.json in the final folder and prints the summary (same text as the editor's CHECK)
static bool WriteWeight(const std::filesystem::path& out, const nlohmann::json& parti, const int W, const int H, const double* const VP, const std::vector<uint8_t>& sopra)
{
   const Export2DWeight::Result w = ComputeWeight(parti, W, H, VP, sopra);
   std::ofstream f(out / "peso.json", std::ios::trunc);
   f << Export2DWeight::ToJson(w).dump(2) << "\n";
   PLOGI << "Export2D: " << Export2DWeight::Summary(w);
   PLOGI << "Export2D: weight: collision shapes exact, lights as in the editor, images on the playfield and memory are estimates (see peso.json)";
   return (bool)f;
}

static bool BakeFinal()
{
   constexpr float soglia = 60.f; // height above which the old 'sopra' layer covers the ball (kept for old runtimes)
   LoadPictureSettings();
   nlohmann::json info;
   try
   {
      std::ifstream f(s_folder / "fondo.json");
      info = nlohmann::json::parse(f);
   }
   catch (const std::exception&)
   {
      PLOGE << "Export2D: fondo.json not readable";
      return false;
   }
   const int W = info.value("larghezza", 0), H = info.value("altezza", 0);
   if (W <= 0 || H <= 0 || info.value("formato_colore", ""s) != "RGBA16F" || info.value("formato_profondita", ""s) != "D32F")
   {
      PLOGE << "Export2D: unsupported static prepass format";
      return false;
   }
   std::vector<uint8_t> colRaw, depRaw;
   if (!ReadBinary(s_folder / "fondo_colore.bin", colRaw, (size_t)W * H * 8) || !ReadBinary(s_folder / "fondo_profondita.bin", depRaw, (size_t)W * H * 4))
   {
      PLOGE << "Export2D: static prepass files missing or with a wrong size";
      return false;
   }
   const bool bottom = info.value("origine_y", "alto"s) == "basso";
   const size_t N = (size_t)W * H;
   // Screen rows from the top
   std::vector<float> lin(N * 3), dep(N);
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
      {
         const size_t si = (size_t)(bottom ? H - 1 - y : y) * W + x, di = (size_t)y * W + x;
         const uint16_t* const c = reinterpret_cast<const uint16_t*>(colRaw.data()) + si * 4;
         for (int k = 0; k < 3; k++)
            lin[di * 3 + k] = HalfToFloat(c[k]);
         dep[di] = reinterpret_cast<const float*>(depRaw.data())[si];
      }
   colRaw.clear();
   depRaw.clear();
   std::vector<uint8_t> rgba(N * 4);
   // Bloom of VPX (R16G): the same conditions and the same size of the bloom buffer as the 3D game, from BloomParams so the
   // photo copies of R17I use the very same numbers. Fallback with a warning when the view does not tell its size.
   const BloomPar bpar = BloomParams(W, H, true);
   const bool bloomActive = bpar.active;
   const float bloomStrength = bpar.strength, bloomFpX = bpar.fpX, bloomFpY = bpar.fpY;
   if (bloomActive)
   {
      // The background gets its own bloom before the tonemapper, as the 3D adds it before the exposure (fs_pp_tonemap.sc:448-450)
      std::vector<float> fondoBloom;
      BloomVPX(lin.data(), W, H, bloomFpX, bloomFpY, bloomStrength, fondoBloom);
      for (size_t i = 0; i < N * 3; i++)
         lin[i] += fondoBloom[i];
   }
   for (size_t i = 0; i < N; i++)
   {
      Tonemap(&lin[i * 3], &rgba[i * 4]);
      rgba[i * 4 + 3] = 255;
   }

   // Table coordinates of each pixel: inverse of view * projection (row vector convention, as VPX)
   double V[16], P[16], VP[16], inv[16], invV[16];
   for (int k = 0; k < 16; k++)
   {
      V[k] = info["view"][k].get<double>();
      P[k] = info["proj"][k].get<double>();
   }
   for (int i = 0; i < 4; i++)
      for (int j = 0; j < 4; j++)
      {
         VP[i * 4 + j] = 0.0;
         for (int k = 0; k < 4; k++)
            VP[i * 4 + j] += V[i * 4 + k] * P[k * 4 + j];
      }
   if (!Invert4(VP, inv) || !Invert4(V, invV))
   {
      PLOGE << "Export2D: camera matrices not invertible";
      return false;
   }
   auto point = [&inv, W, H](int x, int y, double z, double* out)
   {
      const double X = (x + 0.5) / W * 2.0 - 1.0, Y = 1.0 - (y + 0.5) / H * 2.0;
      double q[4];
      for (int j = 0; j < 4; j++)
         q[j] = X * inv[j] + Y * inv[4 + j] + z * inv[8 + j] + inv[12 + j];
      for (int k = 0; k < 3; k++)
         out[k] = q[k] / q[3];
   };
   // Depth convention: [0,1] -> NDC [-1,1] (OpenGL) or already [0,1] (D3D/Vulkan): the one putting the playfield at ~0
   bool gl;
   {
      const int cx = W / 2, cy = (int)(H * 0.6);
      const double d = dep[(size_t)cy * W + cx];
      double pg[3], pd[3];
      point(cx, cy, d * 2.0 - 1.0, pg);
      point(cx, cy, d, pd);
      gl = fabs(pg[2]) < fabs(pd[2]);
   }
   // Eye position: where the rays of the pixels meet (least squares). Not the view matrix translation: the cabinet
   // view uses an off axis projection, whose eye is elsewhere
   double cam[3];
   {
      double A[9] = {}, bb[3] = {};
      for (const auto& [px, py] : { std::pair { 0, 0 }, { W - 1, 0 }, { 0, H - 1 }, { W - 1, H - 1 }, { W / 2, H / 2 } })
      {
         double n[3], f[3], u[3];
         point(px, py, gl ? -1.0 : 0.0, n);
         point(px, py, 0.5, f);
         const double l = sqrt((f[0] - n[0]) * (f[0] - n[0]) + (f[1] - n[1]) * (f[1] - n[1]) + (f[2] - n[2]) * (f[2] - n[2]));
         for (int k = 0; k < 3; k++)
            u[k] = (f[k] - n[k]) / l;
         for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++)
            {
               const double m = (r == c ? 1.0 : 0.0) - u[r] * u[c];
               A[r * 3 + c] += m;
               bb[r] += m * n[c];
            }
      }
      const double det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
      for (int k = 0; k < 3; k++)
      {
         double M[9];
         std::copy(A, A + 9, M);
         for (int r = 0; r < 3; r++)
            M[r * 3 + k] = bb[r];
         cam[k] = (M[0] * (M[4] * M[8] - M[5] * M[7]) - M[1] * (M[3] * M[8] - M[5] * M[6]) + M[2] * (M[3] * M[7] - M[4] * M[6])) / det;
      }
      PLOGI << "Export2D: eye " << cam[0] << ' ' << cam[1] << ' ' << cam[2] << " (view matrix: " << invV[12] / invV[15] << ' ' << invV[13] / invV[15] << ' ' << invV[14] / invV[15] << ')';
   }
   std::vector<float> height(N), dist(N);
   std::vector<uint8_t> empty(N);
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
      {
         const size_t i = (size_t)y * W + x;
         double p[3];
         point(x, y, gl ? dep[i] * 2.0 - 1.0 : (double)dep[i], p);
         empty[i] = dep[i] >= 0.999999f;
         height[i] = (float)p[2];
         dist[i] = empty[i] ? 1e9f : (float)sqrt((p[0] - cam[0]) * (p[0] - cam[0]) + (p[1] - cam[1]) * (p[1] - cam[1]) + (p[2] - cam[2]) * (p[2] - cam[2]));
      }
   // Transparency map (2026-12-03): depth of the opaque top (static prepass, then the opaque parts at rest) and the
   // see-through parts with their opacity, combined after the sprite lists are read
   std::vector<float> depOpaque = dep;
   // See-through parts of the layer at rest: depth file, material opacity and — since R16Z (06/12/2026) — the file with
   // their transmission measured by the VPX renderer (empty when that part was not measured: the material opacity is used)
   struct SeeThrough
   {
      string file;
      float opacity;
      string trasmissione;
      bool pallina; // R16Z: in VPX does the part hide the ball (true) or is the ball drawn over it (false)?
      bool misurata = false; // the transmission file was read: T holds the veil measured by the renderer
      std::vector<uint8_t> T;
   };
   std::vector<SeeThrough> seeThrough;
   bool haveOpaque = false;

   // Ball sprite (ours): steel sphere 128x128 with a soft edge
   std::vector<uint8_t> ball(128 * 128 * 4);
   {
      const int n = 128;
      float l[3] = { -0.4f, -0.6f, 0.7f };
      const float ll = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
      for (float& v : l)
         v /= ll;
      for (int y = 0; y < n; y++)
         for (int x = 0; x < n; x++)
         {
            const float u = (x + 0.5f) / n * 2.f - 1.f, v = (y + 0.5f) / n * 2.f - 1.f, r2 = u * u + v * v;
            const float nz = sqrtf(std::clamp(1.f - r2, 0.f, 1.f));
            const float dif = std::clamp(u * l[0] + v * l[1] + nz * l[2], 0.f, 1.f);
            const float base = 0.25f + 0.55f * dif + 0.9f * std::pow(dif, 40.f) + 0.15f * (1.f - nz);
            uint8_t* const o = &ball[((size_t)y * n + x) * 4];
            o[0] = o[1] = (uint8_t)std::clamp(base * 255.f, 0.f, 255.f);
            o[2] = (uint8_t)std::clamp(base * 1.03f * 255.f, 0.f, 255.f);
            o[3] = (uint8_t)(std::clamp((1.f - sqrtf(r2)) * n / 2.f, 0.f, 1.f) * 255.f);
         }
   }

   // Sprites of the steps: 8 bits images (parts at rest fused in the table, lights as additive images)
   struct Img
   {
      nlohmann::json e;
      int y0, w, h;
      std::vector<uint8_t> px; // RGBA8
      int scala = 1;           // the image covers w * scala x h * scala baked pixels (the halo is stored at 1/4)
   };
   std::vector<Img> imgs;
   std::vector<Img> bagliori; // R20D: the glow sprites of the lights that tinge (one per colour), added to imgs after the loop
   std::vector<nlohmann::json> emptyStates;
   std::vector<float> refLin; // lights reference (parts at rest, lights off), linear colors, rows from the top
   std::vector<uint8_t> ref8; // Tonemap(refLin + B(refLin)): the reference the light sprites are measured against (bloom on)
   // rif + B(rif) in 8 bits: the reference the light sprites are measured against. With the bloom on it is ref8 (computed
   // once for the whole image), else the same Tonemap of refLin (or of the baked background when the reference is missing)
   auto preOf = [&ref8, &refLin, &lin](const size_t ti, uint8_t* const pre)
   {
      if (!ref8.empty())
      {
         memcpy(pre, &ref8[ti * 3], 3);
         return;
      }
      Tonemap(refLin.empty() ? &lin[ti * 3] : &refLin[ti * 3], pre);
   };
   // The same without the bloom, only to count the lights the old export discarded (when the reference is missing this is
   // the bloomed background, which is what the old code used too)
   auto prePlainOf = [&refLin, &lin](const size_t ti, uint8_t* const pre)
   { Tonemap(refLin.empty() ? &lin[ti * 3] : &refLin[ti * 3], pre); };
   int luciAlone = 0, luciRecuperate = 0; // lights with a halo sprite, and lights that only the halo makes visible
   int flaNuclei = 0, flaAlone = 0;       // baked flashers with a nucleus and with a halo (R16J)
   int aloneAlBordo = 0; // halos still visible on a side of their rectangle at the kernel reach (cut halos: must stay 0)
   int aloneBordoMax = 0; // largest level found there
   Img alone { nlohmann::json(), 0, 0, 0, {} }; // halo of the current light (second additive sprite, 1/4 per side)
   bool haveAlone = false;
   for (const char* const passo : { "palette", "luci", "pezzi", "palla" })
   {
      nlohmann::json list;
      try
      {
         std::ifstream f(s_folder / ("sprite_"s + passo + ".json"));
         list = nlohmann::json::parse(f);
      }
      catch (const std::exception&)
      {
         PLOGE << "Export2D: sprite_" << passo << ".json not readable";
         return false;
      }
      for (const auto& e : list["sprite"])
      {
         const int w = e.value("w", 0), h = e.value("h", 0);
         if ((!w || !h) && (IsState(e.value("tipo", ""s)) || IsScriptKind(e.value("tipo", ""s))))
         {
            emptyStates.push_back(e); // state with nothing to show (target dropped, ring hidden): an empty frame
            continue;
         }
         if (!w || !h)
            continue;
         if (e.value("tipo", ""s) == "luce_rif")
         {
            std::vector<uint8_t> raw;
            if (w != W || h != H || !ReadBinary(s_folder / e.value("file", ""s), raw, N * 8))
            {
               PLOGE << "Export2D: lights reference missing or with a wrong size";
               return false;
            }
            refLin.resize(N * 3);
            for (int y = 0; y < H; y++)
               for (int x = 0; x < W; x++)
               {
                  const uint16_t* const c = reinterpret_cast<const uint16_t*>(raw.data()) + ((size_t)(bottom ? H - 1 - y : y) * W + x) * 4;
                  for (int k = 0; k < 3; k++)
                     refLin[((size_t)y * W + x) * 3 + k] = HalfToFloat(c[k]);
               }
            if (bloomActive)
            {
               // B(refLin) once for the whole image: every light sprite is measured against Tonemap(refLin + B(refLin))
               std::vector<float> refBloom;
               BloomVPX(refLin.data(), W, H, bloomFpX, bloomFpY, bloomStrength, refBloom);
               ref8.resize(N * 3);
               for (size_t i = 0; i < N; i++)
               {
                  const float v[3] = { refLin[i * 3] + refBloom[i * 3], refLin[i * 3 + 1] + refBloom[i * 3 + 1], refLin[i * 3 + 2] + refBloom[i * 3 + 2] };
                  Tonemap(v, &ref8[i * 3]);
               }
               PLOGI << "Export2D: bloom of the lights reference computed (Tonemap of the table at rest + its bloom)";
            }
            continue;
         }
         if (e.value("tipo", ""s) == "trasparente_prof")
         {
            if (w == W && h == H)
               seeThrough.push_back({ e.value("file", ""s), e.value("valore", 1.f), e.value("trasmissione", ""s), e.value("pallina", 1) != 0 });
            continue;
         }
         if (e.value("tipo", ""s) == "riposo_prof_opaca")
         {
            std::vector<uint8_t> rd;
            if (w != W || h != H || !ReadBinary(s_folder / e.value("file", ""s), rd, N * 4))
            {
               PLOGE << "Export2D: opaque depth of the parts at rest missing or with a wrong size, no transparency map";
               continue;
            }
            for (int y = 0; y < H; y++)
               for (int x = 0; x < W; x++)
               {
                  const size_t i = (size_t)y * W + x;
                  depOpaque[i] = std::min(depOpaque[i], reinterpret_cast<const float*>(rd.data())[(size_t)(bottom ? H - 1 - y : y) * W + x]);
               }
            haveOpaque = true;
            continue;
         }
         if (e.value("tipo", ""s) == "riposo_prof")
         {
            // Parts at rest in the distance map (opaque and transparent ones): the ball passes under them
            std::vector<uint8_t> rd;
            if (w != W || h != H || !ReadBinary(s_folder / e.value("file", ""s), rd, N * 4))
            {
               PLOGE << "Export2D: depth of the parts at rest missing or with a wrong size";
               return false;
            }
            size_t changed = 0;
            for (int y = 0; y < H; y++)
               for (int x = 0; x < W; x++)
               {
                  const size_t i = (size_t)y * W + x;
                  const float d = reinterpret_cast<const float*>(rd.data())[(size_t)(bottom ? H - 1 - y : y) * W + x];
                  if (!(d < dep[i] - 1e-6f))
                     continue;
                  double p[3];
                  point(x, y, gl ? d * 2.0 - 1.0 : (double)d, p);
                  dep[i] = d;
                  empty[i] = 0;
                  height[i] = (float)p[2];
                  dist[i] = (float)sqrt((p[0] - cam[0]) * (p[0] - cam[0]) + (p[1] - cam[1]) * (p[1] - cam[1]) + (p[2] - cam[2]) * (p[2] - cam[2]));
                  changed++;
               }
            PLOGI << "Export2D: parts at rest in the distance map (" << changed << " pixels)";
            continue;
         }
         std::vector<uint8_t> raw;
         bool coppia = e.value("doppia", 0) != 0; // file with capture + reference of the pair (R16J3)
         if (!ReadBinary(s_folder / e.value("file", ""s), raw, (size_t)w * h * (coppia ? 16 : 8)))
         {
            PLOGE << "Export2D: sprite file " << e.value("file", ""s) << " missing or with a wrong size";
            return false;
         }
         const int x0 = e.value("x", 0);
         const int y0 = bottom ? H - (e.value("y", 0) + h) : e.value("y", 0);
         const string kind = e.value("tipo", ""s);
         // Reference of the pair: the same pixels from the frame taken right before the part (rows as stored). When the
         // file has no pair, the single reference of the beginning of the bake is used, as before
         const uint8_t* const rifCoppia = coppia ? raw.data() + (size_t)w * h * 8 : nullptr;
         if (!rifCoppia)
            coppia = false;
         auto rifDiCoppia = [&rifCoppia, &bottom, w, h](const int x, const int y, uint8_t* const pre)
         {
            const uint16_t* const c = reinterpret_cast<const uint16_t*>(rifCoppia) + ((size_t)(bottom ? h - 1 - y : y) * w + x) * 4;
            const float cf[3] = { HalfToFloat(c[0]), HalfToFloat(c[1]), HalfToFloat(c[2]) };
            Tonemap(cf, pre);
         };
         if (kind == "palla" && !BallFrameWhole(list, w, h))
            continue; // baked ball partly covered by something: stretched to a whole ball it would show half a ball
         if ((kind == "luce" || kind == "flasher") && bloomActive)
         {
            // HALO of the light (owner 2026-12-06): a SECOND additive sprite of the same light, holding only what the
            // bloom of VPX adds around it:
            //    alone = max(0, [Tonemap(rif + luce + B(rif + luce)) - Tonemap(rif + B(rif))] - nucleo)
            // where nucleo = Tonemap(rif + luce) - Tonemap(rif) is the sprite of R16F, which stays EXACTLY as it was. The
            // sum of the two images, drawn additively one after the other, is the bloomed sprite of R16G. The halo is
            // stored at 1/4 per side (a 4x4 average): it is a wide, smooth glow, so it loses nothing visible and costs 16
            // times less memory, which is what keeps the table inside the memory budget of the device (278 -> <256 MB).
            // B(rif) is the whole image (ref8, computed once). B(rif + luce) is computed only around the light: the cutoff
            // is NOT linear (clamp, max, division by the brightness), so the bloom of the light cannot be added to the
            // bloom of the reference and is computed on the light-on colors. A rectangle around the light is enough
            // because outside it the light changes nothing and the blur of nothing is nothing; the rectangle is enlarged
            // by the reach of the kernel so the halo is never cut inside it.
            // The halo of a light at partial intensity is scaled by the same factor as the light (Play2D draws both with
            // alpha = currentIntensity / full): approximation accepted by the owner, the 3D computes the bloom on the
            // already lit frame so its halo grows less than linearly.
            // R16J (2026-12-06): the same halo for the flashers. Their nucleus is drawn 'over' the table (see below), so
            // what it already contributes is t - rif even when negative (a decal that darkens).
            constexpr int SCALA = 4; // the halo image is 1/4 per side
            // Border of the rectangle: exactly the reach of the kernel, in baked pixels. In VPX the radius of the bloom is
            // proportional to the resolution (the kernel is in texels of a buffer that is 1/4 of the frame), so a fixed
            // minimum in pixels would be right on a big screen and huge on a small one: on the 470x1024 bake of the
            // Raspberry Pi a minimum of 150 px per side made every halo as wide as the whole table (R16K: the halos were
            // 83 % of the pixels drawn, 15 screens per frame). +2 px of margin for the bilinear of the blur and of the
            // upsample. Whatever the light does not reach is cut anyway by the trim to the cells above 1/255 below.
            const int bord = (int)std::ceil(BLOOM_REACH * std::max(bloomFpX, bloomFpY)) + 2;
            constexpr int LATO_MAX = 2044; // an atlas page is 2048 (D-010): an image can never be larger than that
            int ex0 = std::max(0, x0 - bord), ey0 = std::max(0, y0 - bord);
            int ex1 = std::min(W - 1, x0 + w - 1 + bord), ey1 = std::min(H - 1, y0 + h - 1 + bord);
            if (ex1 - ex0 + 1 > LATO_MAX || ey1 - ey0 + 1 > LATO_MAX)
            {
               ex0 = std::clamp(x0 - std::max(0, (LATO_MAX - w) / 2), 0, std::max(0, W - LATO_MAX));
               ey0 = std::clamp(y0 - std::max(0, (LATO_MAX - h) / 2), 0, std::max(0, H - LATO_MAX));
               ex1 = std::min(W - 1, ex0 + LATO_MAX - 1);
               ey1 = std::min(H - 1, ey0 + LATO_MAX - 1);
               PLOGW << "Export2D: light '" << e.value("nome", ""s) << "' with a halo wider than an atlas page: halo cut at the page size";
            }
            const int ew = ex1 - ex0 + 1, eh = ey1 - ey0 + 1;
            // Sides of the rectangle that really are at the kernel reach (and not cut by the edge of the table): only on
            // those a halo touching the border means the border is too narrow
            const bool bordoL = ex0 == x0 - bord, bordoR = ex1 == x0 + w - 1 + bord;
            const bool bordoT = ey0 == y0 - bord, bordoB = ey1 == y0 + h - 1 + bord;
            // rif + luce over the rectangle: the reference, replaced by the capture where the capture exists (the light's
            // own rectangle: outside it the light brightens nothing, see the mask of SaveSprite). Maschera = the pixels of
            // the light itself (the alpha of the capture), used only for the count of the lights the halo makes visible
            std::vector<float> rect((size_t)ew * eh * 3);
            std::vector<uint8_t> maschera((size_t)ew * eh, 0);
            for (int y = 0; y < eh; y++)
               for (int x = 0; x < ew; x++)
               {
                  const size_t ri = ((size_t)y * ew + x) * 3, ti = (size_t)(ey0 + y) * W + (ex0 + x);
                  const int cx = ex0 + x - x0, cy = ey0 + y - y0;
                  if (cx >= 0 && cx < w && cy >= 0 && cy < h)
                  {
                     const uint16_t* const c = reinterpret_cast<const uint16_t*>(raw.data()) + ((size_t)(bottom ? h - 1 - cy : cy) * w + cx) * 4;
                     for (int k = 0; k < 3; k++)
                        rect[ri + k] = HalfToFloat(c[k]);
                     maschera[(size_t)y * ew + x] = HalfToFloat(c[3]) > 0.5f ? 1 : 0;
                  }
                  else
                     for (int k = 0; k < 3; k++)
                        rect[ri + k] = refLin.empty() ? lin[ti * 3 + k] : refLin[ti * 3 + k];
               }
            std::vector<float> bloomRect;
            BloomVPX(rect.data(), ew, eh, bloomFpX, bloomFpY, bloomStrength, bloomRect);
            const int aw = (ew + SCALA - 1) / SCALA, ah = (eh + SCALA - 1) / SCALA; // 1/4 per side
            std::vector<int> somma((size_t)aw * ah * 3, 0); // per cell 4x4: sum of the halo, then the average
            std::vector<int> conta((size_t)aw * ah, 0);
            for (int y = 0; y < eh; y++)
               for (int x = 0; x < ew; x++)
               {
                  const size_t idx = (size_t)y * ew + x, ri = idx * 3, ti = (size_t)(ey0 + y) * W + (ex0 + x);
                  const size_t ci = (size_t)(y / SCALA) * aw + (x / SCALA);
                  const bool inLuce = maschera[idx] != 0;
                  int core[3] = { 0, 0, 0 };
                  if (inLuce)
                  {
                     // the nucleus of R16F on this pixel: Tonemap(rif + luce) - Tonemap(rif), without the bloom
                     uint8_t t0[3], p0[3];
                     Tonemap(&rect[ri], t0);
                     const int cx = ex0 + x - x0, cy = ey0 + y - y0;
                     if (coppia && cx >= 0 && cx < w && cy >= 0 && cy < h)
                        rifDiCoppia(cx, cy, p0);
                     else
                        prePlainOf(ti, p0);
                     for (int k = 0; k < 3; k++)
                        core[k] = kind == "flasher" ? (int)t0[k] - (int)p0[k] : std::max(0, (int)t0[k] - (int)p0[k]);
                  }
                  conta[ci]++;
                  if (core[0] == 0 && core[1] == 0 && core[2] == 0 && bloomRect[ri] == 0.f && bloomRect[ri + 1] == 0.f && bloomRect[ri + 2] == 0.f)
                     continue; // nothing of the light reaches here: the halo is exactly 0
                  uint8_t pre[3], t[3];
                  float v[3];
                  preOf(ti, pre);
                  for (int k = 0; k < 3; k++)
                     v[k] = rect[ri + k] + bloomRect[ri + k];
                  Tonemap(v, t);
                  for (int k = 0; k < 3; k++)
                     somma[ci * 3 + k] += std::max(0, (int)t[k] - (int)pre[k] - core[k]); // only the halo
               }
            // Cut to the cells where the halo can be seen (> 1/255, i.e. at least one level of difference)
            std::vector<uint8_t> apx((size_t)aw * ah * 4, 0);
            int ax0 = aw, ay0 = ah, ax1 = -1, ay1 = -1;
            for (int y = 0; y < ah; y++)
               for (int x = 0; x < aw; x++)
               {
                  const size_t ci = (size_t)y * aw + x;
                  if (!conta[ci])
                     continue;
                  uint8_t* const o = &apx[ci * 4];
                  for (int k = 0; k < 3; k++)
                     o[k] = (uint8_t)std::lround((double)somma[ci * 3 + k] / conta[ci]);
                  if (o[0] || o[1] || o[2])
                  {
                     o[3] = 255;
                     ax0 = std::min(ax0, x);
                     ax1 = std::max(ax1, x);
                     ay0 = std::min(ay0, y);
                     ay1 = std::max(ay1, y);
                     // R16R: a halo that is still visible on a side of the rectangle that really is at the kernel reach is a
                     // halo cut by its border (the trim below would keep a straight edge where the glow should fade out)
                     if ((bordoL && x == 0) || (bordoR && x == aw - 1) || (bordoT && y == 0) || (bordoB && y == ah - 1))
                     {
                        aloneAlBordo++;
                        aloneBordoMax = std::max(aloneBordoMax, std::max((int)o[0], std::max((int)o[1], (int)o[2])));
                     }
                  }
               }
            if (ax1 >= ax0)
            {
               // the image of the halo, in baked pixels of the quad: w/h are multiplied by the scale further down
               alone = Img { e, ey0 + ay0 * SCALA, ax1 - ax0 + 1, ay1 - ay0 + 1, std::vector<uint8_t>((size_t)(ax1 - ax0 + 1) * (ay1 - ay0 + 1) * 4, 0) };
               alone.scala = SCALA;
               for (int y = 0; y < alone.h; y++)
                  memcpy(&alone.px[(size_t)y * alone.w * 4], &apx[((size_t)(ay0 + y) * aw + ax0) * 4], (size_t)alone.w * 4);
               alone.e["tipo"] = kind == "flasher" ? "flasher_alone" : "luce_alone"; // same name of its part: the game finds it
               alone.e["fonte"] = e.value("nome", ""s);
               alone.e["x"] = ex0 + ax0 * SCALA;
               alone.e["y"] = bottom ? H - alone.y0 - alone.h : alone.y0; // stored rows (the final json uses y0)
               alone.e["w"] = alone.w;
               alone.e["h"] = alone.h;
               haveAlone = true;
            }
         }
         Img img { e, y0, w, h, std::vector<uint8_t>((size_t)w * h * 4, 0) };
         uint8_t maxAdd = 0;
         int flaPx = 0; // pixels the flasher visibly changes (its nucleus is drawn only there)
         for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
               const uint16_t* const c = reinterpret_cast<const uint16_t*>(raw.data()) + ((size_t)(bottom ? h - 1 - y : y) * w + x) * 4;
               const float cf[3] = { HalfToFloat(c[0]), HalfToFloat(c[1]), HalfToFloat(c[2]) };
               uint8_t t[3];
               Tonemap(cf, t);
               uint8_t* const o = &img.px[((size_t)y * w + x) * 4];
               if (HalfToFloat(c[3]) <= 0.5f)
               {
                  if (kind != "luce" && kind != "riposo" && kind != "flasher")
                     memcpy(o, t, 3); // transparent, but with its color: no dark fringe when the image is filtered
                  continue;
               }
               const size_t ti = (size_t)(y0 + y) * W + (x0 + x);
               if (kind == "riposo")
               {
                  memcpy(&rgba[ti * 4], t, 3); // never changes in the 2D game: fused in the table
               }
               else if (kind == "flasher")
               {
                  // NUCLEUS of the flasher (R16J, 2026-12-06): NOT a difference but the flasher as VPX draws it, put 'over'
                  // the table by the 2D game (SRC_ALPHA / INVSRC_ALPHA, alpha x f). At f = 1 the pixel is exactly the one
                  // of the 3D capture, so a decal that DARKENS the table works too. Alpha only where the flasher changes
                  // the picture by more than one level: everywhere else the table of the 2D game stays as it is.
                  uint8_t pre[3];
                  if (coppia)
                     rifDiCoppia(x, y, pre);
                  else
                     prePlainOf(ti, pre);
                  int d = 0;
                  for (int k = 0; k < 3; k++)
                     d = std::max(d, std::abs((int)t[k] - (int)pre[k]));
                  if (d > 1)
                  {
                     memcpy(o, t, 3);
                     o[3] = 255;
                     flaPx++;
                  }
               }
               else if (kind == "luce")
               {
                  uint8_t pre[3];
                  if (coppia)
                     rifDiCoppia(x, y, pre); // reference of the pair: the light against the frame right before it
                  else
                     prePlainOf(ti, pre); // the nucleus has no bloom: exactly the sprite of R16F (the halo is a second image)
                  for (int k = 0; k < 3; k++)
                  {
                     o[k] = (uint8_t)std::max(0, (int)t[k] - (int)pre[k]);
                     maxAdd = std::max(maxAdd, o[k]);
                  }
                  o[3] = 255;
               }
               else
               {
                  memcpy(o, t, 3);
                  o[3] = 255;
               }
            }
         const bool troppoGrande = kind == "flasher" && (w > 2048 || h > 2048); // an atlas page is 2048 (D-010)
         if (troppoGrande)
         {
            // A flasher bigger than a page cannot be baked without cutting it: it stays drawn live by the game, whole
            PLOGW << "Export2D: flasher '" << e.value("nome", ""s) << "' image " << w << "x" << h << " larger than an atlas page: left drawn live";
            haveAlone = false;
            continue;
         }
         // R20D2 (07/12/2026): a bulb light that TINGES multiplies the table (light.cpp ~730: REVSUBTRACT / INVSRC_COLOR and
         // fs_light.sc: result = under * (1 + atten * intensity * colour)), so the sprite it leaves is the TABLE times the
         // halo. Here the coefficient k of the model
         //     sprite = fondo * atten * colore * intensita_cotta * k,   atten = pow(max(1 - |p - centro| / falloff, 1e-4), power)
         // is measured per colour by least squares on the very pixels of the baked image (fondo = the table at rest the bake
         // already has, p = table point of the pixel from the depth map of the bake, centro = rif of the light), and the mean
         // residual is written in the log: the game rebuilds the halo with this k on the table it draws.
         if (kind == "luce" && e.contains("colore") && e.contains("rif"))
         {
            const Light* const lu = g_pplayer->m_ptable->GetLight(e.value("nome", ""s));
            if (lu && lu->m_d.m_BulbLight && lu->m_d.m_modulate_vs_add >= 0.5f && dep.size() == (size_t)W * H)
            {
               const double fall = std::max((double)lu->m_d.m_falloff, 1.0), fp = std::max((double)lu->m_d.m_falloff_power, 0.01);
               const double inten = std::max(e.value("intensita_cotta", 1.f), 1e-4f);
               const int col = e.value("colore", 0);
               const double cc[3] = { (double)(col & 255) / 255.0, (double)((col >> 8) & 255) / 255.0, (double)((col >> 16) & 255) / 255.0 };
               const double cx = e["rif"][0].get<double>(), cy = e["rif"][1].get<double>(), cz = e["rif"][2].get<double>();
               auto modello = [&](const int x, const int y, const int k2, double& m, int& sp) -> bool
               {
                  const size_t ti = (size_t)(y0 + y) * W + (x0 + x);
                  if (ti >= (size_t)W * H || dep[ti] >= 0.999999f)
                     return false;
                  double p[3];
                  point(x0 + x, y0 + y, gl ? dep[ti] * 2.0 - 1.0 : (double)dep[ti], p);
                  const double dx = p[0] - cx, dy = p[1] - cy, dz = p[2] - cz;
                  const double atten = pow(std::max(1.0 - sqrt(dx * dx + dy * dy + dz * dz) / fall, 1e-4), fp);
                  m = (double)rgba[ti * 4 + k2] * atten * cc[k2] * inten;
                  sp = img.px[((size_t)y * w + x) * 4 + k2];
                  return true;
               };
               // R20D4 (07/12/2026, director: the tonemap of VPX is not linear per channel, a single k got red and green
               // wrong): ONE k PER CHANNEL, least squares per channel.
               double num[3] = { 0.0, 0.0, 0.0 }, den[3] = { 0.0, 0.0, 0.0 };
               for (int y = 0; y < h; y++)
                  for (int x = 0; x < w; x++)
                     for (int k2 = 0; k2 < 3; k2++)
                     {
                        double m;
                        int sp;
                        if (modello(x, y, k2, m, sp))
                        {
                           num[k2] += (double)sp * m;
                           den[k2] += m * m;
                        }
                     }
               double kk[3];
               for (int k2 = 0; k2 < 3; k2++)
                  kk[k2] = den[k2] > 0.0 ? num[k2] / den[k2] : 0.0;
               double err[3] = { 0.0, 0.0, 0.0 };
               double nerr[3] = { 0.0, 0.0, 0.0 };
               for (int y = 0; y < h; y++)
                  for (int x = 0; x < w; x++)
                     for (int k2 = 0; k2 < 3; k2++)
                     {
                        double m;
                        int sp;
                        if (modello(x, y, k2, m, sp))
                        {
                           err[k2] += fabs((double)sp - kk[k2] * m);
                           nerr[k2] += 1.0;
                        }
                     }
               const double totN = nerr[0] + nerr[1] + nerr[2];
               const double residuo = totN > 0.0 ? (err[0] + err[1] + err[2]) / totN : 0.0;
               const float kMedia = (float)((kk[0] + kk[1] + kk[2]) / 3.0); // the single field of R20D2, kept for an older Play2D
               PLOGI << "Export2D: light that tinges '" << e.value("nome", ""s) << "' colour " << col << ": k = [" << kk[0] << ", " << kk[1] << ", " << kk[2]
                     << "] (least squares per channel on " << (int)totN << " channels), mean residual " << residuo << " levels (per channel "
                     << (nerr[0] > 0.0 ? err[0] / nerr[0] : 0.0) << ", " << (nerr[1] > 0.0 ? err[1] / nerr[1] : 0.0) << ", "
                     << (nerr[2] > 0.0 ? err[2] / nerr[2] : 0.0) << "), falloff " << fall << " power " << fp
                     << ", baked intensity " << inten << ", centre " << cx << ", " << cy << ", " << cz;
               img.e["k"] = kMedia;
               img.e["k_rgb"] = { (float)kk[0], (float)kk[1], (float)kk[2] };
               img.e["errore"] = (float)residuo;
               // R20D (07/12/2026, director after the owner's photo on the phone: the halo of a light that tinges came out as
               // SQUARES with hard borders and halved the frame rate): the glow is a PLAIN SOFT ROUND DISC of the colour of the
               // light, and since R20D it is the ONLY sprite Play2D draws for a light that tinges (the nucleus of such a light
               // is never drawn, and its «alone» image is skipped: see Play2D::DrawLightsPass). It must therefore hold the WHOLE
               // halo, not a part of it.
               // R21B (08/12/2026, director: on the phone the glow was there but almost invisible while VPX shows it well): the
               // disc was made up (alpha = pow(1 - d/R, 2) * 0.55, R = falloff / 2), i.e. a peak of 0.55 at the centre and half
               // of the radius of the light. VPX does not do that: a bulb light that tinges MULTIPLIES the table by
               //     1 + atten * intensity * colour,   atten = pow(max(1 - d / falloff, 1e-4), falloff_power)
               // (Light::RenderSetup + fs_light.sc, the same numbers the file of the table carries). One additive quad gives the
               // same amount up to saturation if its per channel contribution is atten * intensity * colour: with ONE alpha
               // channel that is exactly alpha = clamp(atten * intensita, 0, 1) and colour = the colour of the light, because
               // alpha * colour_k = clamp(atten*I) * colour_k. Radius = the FALLOFF of the light (the radius VPX uses), not
               // half of it, and the peak is 1 (saturated) where VPX saturates too: no invented numbers, nothing to tune.
               // At runtime Play2D multiplies the alpha by f = live intensity / cooked intensity, and clamp(atten*I_viva) =
               // f * clamp(atten*I_cotta) as long as the two saturate together (I_viva <= I_cotta, which is the case: the
               // script only lowers the intensity of the cooked state).
               {
                  const double R = std::max(fall, 1.0);
                  double cpx, cpy, epx, epy;
                  FotoPixel(Vertex3Ds((float)cx, (float)cy, (float)cz), cpx, cpy);
                  FotoPixel(Vertex3Ds((float)(cx + R), (float)cy, (float)cz), epx, epy);
                  const double rpx = std::fabs(epx - cpx);
                  PLOGI << "Export2D: glow disc of the light that tinges '" << e.value("nome", ""s) << "' colour " << col << ": R " << R
                        << " table units = " << rpx << " baked pixels, sprite " << (int)std::lround(2.0 * rpx) + 1 << " px, alpha = clamp(atten * "
                        << inten << ", 0, 1) (VPX), atten = pow(1 - d/R, " << fp << ")";
                  if (rpx >= 1.5)
                  {
                     const int D = std::max(4, (int)std::lround(2.0 * rpx) + 1);
                     Img bag { e, 0, D, D, std::vector<uint8_t>((size_t)D * D * 4, 0) };
                     const double centro = D * 0.5;
                     for (int y = 0; y < D; y++)
                        for (int x = 0; x < D; x++)
                        {
                           const double d = std::hypot((double)x + 0.5 - centro, (double)y + 0.5 - centro) / rpx * R;
                           // R21B: the amount of light of VPX itself, saturated at 1 (see the note above)
                           const double atten = std::pow(std::max(1.0 - d / R, 0.0), fp);
                           const double a = std::clamp(atten * inten, 0.0, 1.0);
                           uint8_t* const o = &bag.px[((size_t)y * D + x) * 4];
                           // R21B: PREMULTIPLIED (rgb = colour * alpha, alpha = alpha): the game draws it with
                           // SRCBLEND = DST_ALPHA, DESTBLEND = ONE, so the halo adds light only where the table is (the alpha of
                           // the target is the shape of the table, written in fondo.png) and the black outside stays black.
                           o[0] = (uint8_t)std::lround((col & 255) * a);
                           o[1] = (uint8_t)std::lround(((col >> 8) & 255) * a);
                           o[2] = (uint8_t)std::lround(((col >> 16) & 255) * a);
                           o[3] = (uint8_t)std::lround(a * 255.0);
                        }
                     bag.e["tipo"] = "luce_bagliore";
                     bag.e["x"] = (int)std::lround(cpx - D * 0.5);
                     bag.y0 = (int)std::lround(cpy - D * 0.5);
                     bag.e["w"] = D;
                     bag.e["h"] = D;
                     bag.e["doppia"] = 0;
                     bag.e["premoltiplicato"] = 1; // R21B: rgb already multiplied by the alpha (see the pixels above)
                     bag.e["file"] = e.value("file", ""s);
                     bag.e["byte_pixel"] = 8;
                     bagliori.push_back(std::move(bag));
                  }
               }
            }
         }
         const bool nucleoVisibile = !(kind == "riposo" || (kind == "luce" && maxAdd < 3) || (kind == "flasher" && flaPx == 0));
         if (!nucleoVisibile && !haveAlone)
            continue;
         if (haveAlone && !nucleoVisibile)
            luciRecuperate++; // nothing of the light itself used to be visible: only its halo is
         if (kind == "flasher")
         {
            flaNuclei += nucleoVisibile ? 1 : 0;
            flaAlone += haveAlone ? 1 : 0;
         }
         // R21G (08/12/2026): A LIGHT THAT LIGHTS THE WHOLE TABLE. On some tables (The Mandalorian) one single GI light
         // really adds light over most of the playfield: measured, its rectangle is 600-700 x 1500-2000 baked pixels (3-5 MB
         // per colour) and the 156 lights alone pass the memory limit of the device (245 of 370 MB). Measured on the real
         // sprites: 95.5 % of those pixels are exactly empty, but the lit ones reach the CORNERS of the rectangle, so a
         // tighter crop saves nothing (the rectangle of the pixels over 16/255 keeps 92 % of the area and still loses 2 %
         // of the light) and a softer threshold does not help either. What is saved here is the RESOLUTION of the nucleus
         // of the BIGGEST lights only: the image is box averaged 2x2 and the game draws it on the same rectangle with the
         // same «scala» the halos already use (see Img::scala at line 3616 and fr["w"] = im.w * im.scala at line 4430).
         // The average is done on PREMULTIPLIED colour (color*alpha) and then divided by the averaged alpha, so the light
         // that is drawn is the exact average of what the four pixels added, both if the game multiplies by alpha and if it
         // adds the color as it is: no dark fringe on the border of the mask.
         // Nothing changes for a table whose lights are smaller than the threshold (MIB: its biggest light sprite is
         // 489x393 = 192177 px, under 512x512 = 262144, so its package stays byte for byte the same).
         // TEST SWITCH VPX_EXPORT2D_LUCI_META: the director decides whether the softening is acceptable; off by default.
         static const bool luceMeta = []() {
            const char* const v = std::getenv("VPX_EXPORT2D_LUCI_META");
            return v && *v && string(v) != "0";
         }();
         // An odd side gives a rectangle ONE pixel wider/taller than the baked one (the last column / row is repeated): a
         // pixel of margin on the border of a soft light, never a hole.
         if (nucleoVisibile && kind == "luce" && luceMeta && w * h >= 262144)
         {
            const int mw = (w + 1) / 2, mh = (h + 1) / 2;
            std::vector<uint8_t> mezza((size_t)mw * mh * 4, 0);
            for (int y = 0; y < mh; y++)
               for (int x = 0; x < mw; x++)
               {
                  int sa = 0, sc[3] = { 0, 0, 0 };
                  for (int dy = 0; dy < 2; dy++)
                     for (int dx = 0; dx < 2; dx++)
                     {
                        const int sy = std::min(2 * y + dy, h - 1), sx = std::min(2 * x + dx, w - 1);
                        const uint8_t* const s = &img.px[((size_t)sy * w + sx) * 4];
                        sa += s[3];
                        for (int k = 0; k < 3; k++)
                           sc[k] += (int)s[k] * (int)s[3];
                     }
                  uint8_t* const o = &mezza[((size_t)y * mw + x) * 4];
                  o[3] = (uint8_t)((sa + 2) / 4);
                  for (int k = 0; k < 3; k++)
                     o[k] = sa > 0 ? (uint8_t)std::clamp((sc[k] + sa / 2) / sa, 0, 255) : 0;
               }
            img.px.swap(mezza);
            img.w = mw;
            img.h = mh;
            img.scala = 2;
            PLOGI << "Export2D: light '" << e.value("nome", ""s) << "' nucleus kept at half resolution (" << mw << 'x' << mh
                  << " pixels drawn on " << w << 'x' << h << ", R21G memory rule)";
         }
         if (nucleoVisibile)
            imgs.push_back(std::move(img));
         if (haveAlone)
         {
            // right after its own light: the game draws the sprites in order and adds them
            luciAlone++;
            imgs.push_back(std::move(alone));
            haveAlone = false;
         }
      }
   }

   // R20D: the glow sprites of the lights that tinge, added after the loop (one per colour, none when the profile is flat)
   for (Img& bg : bagliori)
      imgs.push_back(std::move(bg));
   if (!bagliori.empty())
      PLOGI << "Export2D: " << bagliori.size() << " glow sprites of the lights that tinge";
   if (bloomActive)
      PLOGI << "Export2D: bloom halo as a second sprite (1/4 per side) for " << luciAlone << " lights (" << luciRecuperate
            << " of them with the nucleus discarded as invisible: only the halo is seen)";
   if (flaNuclei || flaAlone)
      PLOGI << "Export2D: flashers baked: " << flaNuclei << " nuclei, " << flaAlone << " halos (1/4 per side)" << (bloomActive ? "" : " (bloom off: no halo)");
   if (aloneAlBordo)
      PLOGW << "Export2D: " << aloneAlBordo << " halo cells still visible on a side of their rectangle at the kernel reach (largest level "
            << aloneBordoMax << ", bord = " << (int)std::ceil(BLOOM_REACH * std::max(bloomFpX, bloomFpY)) + 2
            << " px): the border is narrower than the tail of the kernel, those halos are cut";
   // Flippers, spinners and gates = ONE full quality sprite each (owner 2026-11-28, D-030), the same rule for every table.
   // The 2D game moves it: flippers turn around the real pivot, spinner plates and gate wires are squeezed across their
   // axis (seen from above a plate turning on its axis gets thinner, then shows on the other side). Pivot and axis are
   // projected here with the baking camera, so they match the baked pixels exactly.
   std::map<string, nlohmann::json> spriteInfo; // part name -> pivot / axis / sense / minimum squeeze
   {
      auto projPx = [&VP, W, H](double x, double y, double z, double& px, double& py)
      {
         double q[4];
         for (int k = 0; k < 4; k++)
            q[k] = x * VP[k] + y * VP[4 + k] + z * VP[8 + k] + VP[12 + k];
         px = (q[0] / q[3] + 1.0) * 0.5 * W;
         py = (1.0 - q[1] / q[3]) * 0.5 * H;
      };
      PinTable* const t = g_pplayer->m_ptable;
      std::vector<size_t> drop;
      for (size_t n = 0; n < imgs.size(); n++)
      {
         const string kind = imgs[n].e.value("tipo", ""s), name = imgs[n].e.value("nome", ""s);
         if ((kind != "flipper" && !IsMover(kind)) || imgs[n].e.value("passo", 0) != 0)
            continue;
         IEditable* part = nullptr;
         for (IEditable* q : t->GetParts())
            if (q->GetName() == name)
               part = q;
         if (!part)
            continue;
         nlohmann::json si;
         if (kind == "flipper")
         {
            const Flipper* const f = static_cast<Flipper*>(part);
            const double z = t->GetSurfaceHeight(f->m_d.m_szSurface, f->m_d.m_Center.x, f->m_d.m_Center.y);
            double px, py, ax, ay, bx, by;
            projPx(f->m_d.m_Center.x, f->m_d.m_Center.y, z, px, py);
            // sense of the screen rotation for a growing VPX angle, with VPX's own rotation of the flipper mesh
            const float a = imgs[n].e.value("valore", 0.f);
            const Vertex3Ds d0 = Matrix3D::MatrixRotateZ(a).MultiplyVectorNoTranslate(Vertex3Ds(0.f, -100.f, 0.f));
            const Vertex3Ds d1 = Matrix3D::MatrixRotateZ(a + 0.1f).MultiplyVectorNoTranslate(Vertex3Ds(0.f, -100.f, 0.f));
            projPx(f->m_d.m_Center.x + d0.x, f->m_d.m_Center.y + d0.y, z, ax, ay);
            projPx(f->m_d.m_Center.x + d1.x, f->m_d.m_Center.y + d1.y, z, bx, by);
            const double s0 = atan2(ay - py, ax - px), s1 = atan2(by - py, bx - px);
            double ds = s1 - s0;
            while (ds > M_PI) ds -= 2.0 * M_PI;
            while (ds < -M_PI) ds += 2.0 * M_PI;
            si = { { "modo", "ruota" }, { "perno", { px, py } }, { "verso", ds / 0.1 } };
         }
         else
         {
            Vertex2D c;
            float h, rot;
            const char* surf;
            if (part->GetItemType() == eItemSpinner)
            {
               const Spinner* const sp = static_cast<Spinner*>(part);
               c = sp->m_d.m_vCenter; h = sp->m_d.m_height; rot = sp->m_d.m_rotation; surf = sp->m_d.m_szSurface.c_str();
            }
            else
            {
               const Gate* const g = static_cast<Gate*>(part);
               c = g->m_d.m_vCenter; h = g->m_d.m_height; rot = g->m_d.m_rotation; surf = g->m_d.m_szSurface.c_str();
            }
            const double z = t->GetSurfaceHeight(surf, c.x, c.y) + h;
            const Vertex3Ds u = Matrix3D::MatrixRotateZ(ANGTORAD(rot)).MultiplyVectorNoTranslate(Vertex3Ds(100.f, 0.f, 0.f));
            double px, py, qx, qy;
            projPx(c.x, c.y, z, px, py);
            projPx(c.x + u.x, c.y + u.y, z, qx, qy);
            const double l = std::max(1e-9, sqrt((qx - px) * (qx - px) + (qy - py) * (qy - py)));
            const double ux = (qx - px) / l, uy = (qy - py) / l, nx = -uy, ny = ux;
            // How far from the axis the part reaches across it (pixels): flat image vs image hanging at rest
            auto reach = [&](const Img& im)
            {
               double r = 0.0;
               for (int y = 0; y < im.h; y++)
                  for (int x = 0; x < im.w; x++)
                     if (im.px[((size_t)y * im.w + x) * 4 + 3] > 127)
                        r = std::max(r, fabs((im.e.value("x", 0) + x + 0.5 - px) * nx + (im.y0 + y + 0.5 - py) * ny));
               return r;
            };
            const double rFlat = reach(imgs[n]);
            double rRest = 0.0;
            for (size_t m = 0; m < imgs.size(); m++)
               if (imgs[m].e.value("nome", ""s) == name && imgs[m].e.value("tipo", ""s) == kind && imgs[m].e.value("passo", 0) == 1)
               {
                  rRest = reach(imgs[m]);
                  drop.push_back(m);
               }
            const double smin = rFlat > 0.0 ? std::clamp(rRest / rFlat, 0.02, 1.0) : 1.0;
            si = { { "modo", "stringi" }, { "perno", { px, py } }, { "asse", { ux, uy } }, { "scala_min", smin } };
         }
         spriteInfo[name + "|" + kind] = si;
      }
      // Old bakes (frame series) or extra images: only the sprite image stays
      for (size_t n = 0; n < imgs.size(); n++)
      {
         const string kind = imgs[n].e.value("tipo", ""s);
         if ((kind == "flipper" || IsMover(kind)) && (imgs[n].e.value("passo", 0) != 0 || !spriteInfo.count(imgs[n].e.value("nome", ""s) + "|" + kind)))
            drop.push_back(n);
      }
      std::sort(drop.begin(), drop.end());
      drop.erase(std::unique(drop.begin(), drop.end()), drop.end());
      for (size_t k = drop.size(); k-- > 0;)
         imgs.erase(imgs.begin() + (std::ptrdiff_t)drop[k]);
      PLOGI << "Export2D: " << spriteInfo.size() << " flippers / spinners / gates as one sprite each";
   }

   // One ball image only (user test 27/11: the ball changed look while moving between the baked positions): the whole baked
   // ball nearest the middle of the table, cut to a clean disc (no table around it, soft edge) from the baking camera
   {
      // R20D (07/12/2026): ONE clean disc FOR EVERY appearance of the ball the registry saw («tavolo|Palla»), variant 0 first
      // (the appearance of the table now, the only one of every bake before R20D: its image is byte for byte the same).
      int nv = 1;
      for (const Img& im : imgs)
         if (im.e.value("tipo", ""s) == "palla")
            nv = std::max(nv, im.e.value("variante", 0) + 1);
      std::vector<int> best((size_t)nv, -1);
      std::vector<double> bestD((size_t)nv, 1e30);
      for (size_t n = 0; n < imgs.size(); n++)
         if (imgs[n].e.value("tipo", ""s) == "palla")
         {
            const int v = std::clamp(imgs[n].e.value("variante", 0), 0, nv - 1);
            const double dx = imgs[n].e.value("bx", 0.f) - 476.0, dy = imgs[n].e.value("by", 0.f) - 1269.0;
            if (dx * dx + dy * dy < bestD[v])
            {
               bestD[v] = dx * dx + dy * dy;
               best[v] = (int)n;
            }
         }
      std::vector<Img> pulite;
      for (int v = 0; v < nv; v++)
      if (best[v] >= 0)
      {
         const Img src = imgs[best[v]];
         auto proj = [&VP, W, H](double x, double y, double z, double& px, double& py)
         {
            double q[4];
            for (int k = 0; k < 4; k++)
               q[k] = x * VP[k] + y * VP[4 + k] + z * VP[8 + k] + VP[12 + k];
            px = (q[0] / q[3] + 1.0) * 0.5 * W;
            py = (1.0 - q[1] / q[3]) * 0.5 * H;
         };
         const double bx = src.e.value("bx", 0.f), by = src.e.value("by", 0.f);
         double cx, cy, ex, ey;
         proj(bx, by, 25.0, cx, cy);
         proj(bx + 25.0, by, 25.0, ex, ey);
         const double R = fabs(ex - cx) * 0.97; // a hair inside: the baked edge holds a thin ring of table
         const int D = std::max(4, (int)ceil(2.0 * R) + 2);
         const double sc = 2.0 * R / (D - 2), sx0 = src.e.value("x", 0), sy0 = src.y0;
         Img out { src.e, 0, D, D, std::vector<uint8_t>((size_t)D * D * 4, 0) };
         for (int v = 0; v < D; v++)
            for (int u = 0; u < D; u++)
            {
               const double du = (u + 0.5 - D * 0.5) * sc, dv = (v + 0.5 - D * 0.5) * sc;
               // bilinear sample of the baked ball (clamped to its image)
               const double fx = std::clamp(cx + du - sx0 - 0.5, 0.0, (double)src.w - 1.001), fy = std::clamp(cy + dv - sy0 - 0.5, 0.0, (double)src.h - 1.001);
               const int ix = (int)fx, iy = (int)fy;
               const double ax = fx - ix, ay = fy - iy;
               uint8_t* const o = &out.px[((size_t)v * D + u) * 4];
               for (int k = 0; k < 3; k++)
               {
                  auto at = [&src, k](int x, int y) { return (double)src.px[((size_t)y * src.w + x) * 4 + k]; };
                  const int x1 = std::min(ix + 1, src.w - 1), y1 = std::min(iy + 1, src.h - 1);
                  o[k] = (uint8_t)std::lround((at(ix, iy) * (1 - ax) + at(x1, iy) * ax) * (1 - ay) + (at(ix, y1) * (1 - ax) + at(x1, y1) * ax) * ay);
               }
               const double d = sqrt(du * du + dv * dv);
               o[3] = (uint8_t)std::lround(std::clamp(R - d + 0.5, 0.0, 1.0) * 255.0);
            }
         out.e["w"] = D;
         out.e["h"] = D;
         out.e["x"] = (int)std::lround(cx - D * 0.5);
         out.y0 = (int)std::lround(cy - D * 0.5);
         out.e["valore"] = (float)v; // the pose value of a ball frame is the index of its appearance
         pulite.push_back(std::move(out));
         PLOGI << "Export2D: one clean ball image (" << D << " px, from the one baked at " << bx << ", " << by << ")";
      }
      if (!pulite.empty())
      {
         imgs.erase(std::remove_if(imgs.begin(), imgs.end(), [](const Img& im) { return im.e.value("tipo", ""s) == "palla"; }), imgs.end());
         for (Img& im : pulite)
            imgs.push_back(std::move(im));
         PLOGI << "Export2D: " << pulite.size() << " ball appearances baked (tavolo|Palla)";
      }
   }

   // Atlas: pages of at most 2048 x 2048 (D-010, the limit of the Raspberry Pi 4 and of many phones), shelves, tallest
   // images first. An image larger than a page is never shrunk without saying it.
   constexpr int LARG = 2048, PAG = 2048;
   // R21J (08/12/2026, owner's decision: il tavolo riempie lo schermo): filling the screen makes the sprites bigger,
   // and one part can now be larger than a page (Pokemon: sprite of 'Flasher9a' 936 x 2149, an image of the script
   // registry). Such a part is NOT put in the atlas: it stays drawn live by the 2D game, whole, exactly as the existing
   // rule already does for a flasher image larger than a page (see the 'left drawn live' warning above): a part without
   // a sprite of its own in the package is drawn from its geometry by Play2D. Before R21J the export simply failed and
   // the whole final folder was lost.
   for (auto it = imgs.begin(); it != imgs.end();)
      if (it->w > LARG || it->h > PAG)
      {
         PLOGW << "Export2D: image of '" << it->e.value("nome", ""s) << "' (" << it->w << " x " << it->h << ") larger than an atlas page " << LARG << " x "
               << PAG << ": left drawn live, not in the atlas";
         it = imgs.erase(it);
      }
      else
         ++it;
   std::stable_sort(imgs.begin(), imgs.end(), [](const Img& a, const Img& b) { return a.h > b.h; });
   struct Place { int page, x, y; };
   std::vector<Place> pos;
   std::vector<int> pageH;
   {
      int page = 0, ax = 0, ay = 0, rip = 0;
      pageH.push_back(1);
      for (const Img& im : imgs)
      {
         if (ax + im.w + 2 > LARG)
         {
            ax = 0;
            ay += rip + 2;
            rip = 0;
         }
         if (ay + im.h > PAG)
         {
            page++;
            pageH.push_back(1);
            ax = ay = rip = 0;
         }
         pos.push_back({ page, ax, ay });
         ax += im.w + 2;
         rip = std::max(rip, im.h);
         pageH[page] = std::max(pageH[page], ay + rip);
      }
   }
   std::vector<std::vector<uint8_t>> atlas(pageH.size());
   for (size_t k = 0; k < pageH.size(); k++)
      atlas[k].assign((size_t)LARG * pageH[k] * 4, 0);
   std::vector<std::pair<string, string>> order;
   std::map<std::pair<string, string>, nlohmann::json> frames;
   std::map<string, nlohmann::json> baglioriJson; // R20D: name#colour -> place of its glow sprite in the atlas
   std::map<string, double> bytesByPart; // memory of the images of each part (budget report)
   std::vector<std::pair<string, string>> profDaCopiare; // R21A: depth maps of the poses to copy into the package (source, name)
   for (size_t n = 0; n < imgs.size(); n++)
   {
      const Img& im = imgs[n];
      const int AH = pageH[pos[n].page];
      for (int y = 0; y < im.h; y++)
         memcpy(&atlas[pos[n].page][((size_t)(pos[n].y + y) * LARG + pos[n].x) * 4], &im.px[(size_t)y * im.w * 4], (size_t)im.w * 4);
      nlohmann::json fr;
      fr["valore"] = im.e.value("valore", 0.f);
      // R20D (07/12/2026): the colour pair and the intensity really cooked for a light image (the 2D game picks the frame
      // of the colour the light has now and divides by the cooked intensity instead of the one of the .vpx). The halo of a
      // light inherits these three fields from its own nucleus image.
      if (im.e.contains("colore"))
         fr["colore"] = im.e.value("colore", 0);
      if (im.e.contains("colore_pieno"))
         fr["colore_pieno"] = im.e.value("colore_pieno", 0);
      if (im.e.contains("intensita_cotta"))
         fr["intensita_cotta"] = im.e.value("intensita_cotta", 0.f);
      if (im.e.contains("rif"))
         fr["rif"] = im.e["rif"]; // R20D: where a moving light was baked (read back when the part is written)
      if (im.e.contains("k"))
         fr["k"] = im.e.value("k", 0.f); // R20D2: coefficient of the halo of a light that tinges, measured on the baked image
      if (im.e.contains("k_rgb"))
         fr["k_rgb"] = im.e["k_rgb"]; // R20D4: one coefficient per channel (red, green, blue)
      // R20D (07/12/2026): the appearance of the ball of this frame («tavolo|Palla»): the game draws the image of the
      // appearance the ball has now. Absent in the packages of before (the game then chooses by position, as before).
      if (im.e.contains("immagine"))
      {
         fr["immagine"] = im.e.value("immagine", ""s);
         fr["decal_mode"] = im.e.value("decal_mode", 0);
         fr["decal"] = im.e.value("decal", ""s);
      }
      if (im.e.contains("errore"))
         fr["errore"] = im.e.value("errore", 0.f);
      // R18D (07/12/2026): a bumper pose of a package carries BOTH numbers VPX animates: the ring offset ("anello", that
      // is also "valore", kept so an old Play2D keeps working) and the skirt tilt in degrees ("gonna_rotx" / "gonna_roty",
      // m_rotx / m_roty of Bumper::UpdateSkirt). Absent for every other kind of part and in the packages of before.
      if (im.e.value("tipo", ""s) == "bumper")
      {
         fr["anello"] = im.e.value("anello", im.e.value("valore", 0.f));
         fr["gonna_rotx"] = im.e.value("gonna_rotx", 0.f);
         fr["gonna_roty"] = im.e.value("gonna_roty", 0.f);
      }
      fr["x"] = im.e.value("x", 0);
      fr["y"] = im.y0;
      // w/h of the quad in baked pixels: the halo is stored at 1/4 per side, so its image is smaller than its rectangle
      // (the game draws the quad from w/h and reads the texture through u0..u1, so the scale is free)
      fr["w"] = im.w * im.scala;
      fr["h"] = im.h * im.scala;
      if (im.scala != 1)
         fr["scala"] = im.scala;
      fr["pagina"] = pos[n].page;
      fr["u0"] = (double)pos[n].x / LARG;
      fr["v0"] = (double)pos[n].y / AH;
      fr["u1"] = (double)(pos[n].x + im.w) / LARG;
      fr["v1"] = (double)(pos[n].y + im.h) / AH;
      if (im.e.value("tipo", ""s) == "palla")
      {
         fr["bx"] = im.e.value("bx", 0.f);
         fr["by"] = im.e.value("by", 0.f);
      }
      // R20D (07/12/2026): the place of the image in the atlas is known now. A glow sprite is NOT a part of the package: its
      // rectangle and its place in the atlas go in the «bagliore» field of the light image with the SAME colour, and the game
      // draws it centred on the live light.
      const std::pair<string, string> key { im.e.value("nome", ""s), im.e.value("tipo", ""s) };
      if (key.second == "luce_bagliore")
      {
         // R21B (08/12/2026): the glow sprite is premultiplied (rgb = colour * alpha) and the game must draw it with
         // SRCBLEND = DST_ALPHA, DESTBLEND = ONE, so that it adds light only on the table (the alpha of the target is the
         // shape of the table, see fondo.png). Said in the package: an older package has no such field and draws as before.
         fr["premoltiplicato"] = im.e.value("premoltiplicato", 0);
         baglioriJson[key.first + "#" + std::to_string(im.e.value("colore", 0))] = fr;
         continue;
      }
      // R18H: which registry pose this image is (the game reads it back, see Play2D ScriptPartFrame)
      if (im.e.contains("posa"))
         fr["posa"] = im.e.value("posa", 0);
      // R21A (08/12/2026): the depth of this pose, taken from the frame that draws it. The file is copied into the package
      // and the frame carries where it is and how to read it (u16, «scala» VPU per step, 0 = the pose does not cover the
      // pixel; «base» is the farthest covered pixel, so dist = base - valore * scala). A package without the field keeps
      // working exactly as before (the game hides the ball behind the parts at rest only).
      if (im.e.contains("prof") && im.e["prof"].is_object())
      {
         const nlohmann::json& pr = im.e["prof"];
         std::vector<uint8_t> raw;
         const int pw = pr.value("w", 0), ph = pr.value("h", 0);
         if (pw > 0 && ph > 0 && ReadBinary(s_folder / pr.value("file", ""s), raw, (size_t)pw * ph * 2))
         {
            string nome = "pose_" + im.e.value("nome", ""s) + "_" + std::to_string(im.e.value("posa", 0)) + ".bin";
            for (char& c : nome)
               if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.'))
                  c = '_';
            if (pw > 0 && ph > 0 && ReadBinary(s_folder / pr.value("file", ""s), raw, (size_t)pw * ph * 2))
            {
               string nome = "pose_" + im.e.value("nome", ""s) + "_" + std::to_string(im.e.value("posa", 0)) + ".bin";
               for (char& c : nome)
                  if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.'))
                     c = '_';
               profDaCopiare.push_back({ pr.value("file", ""s), nome });
               nlohmann::json pf = pr;
               pf["file"] = nome;
               fr["prof"] = pf;
            }
         }
         else
            PLOGE << "Export2D: depth of pose " << im.e.value("posa", 0) << " of '" << im.e.value("nome", ""s) << "' missing in the work folder, the ball is not put behind this pose";
      }
      if (const auto it = spriteInfo.find(key.first + "|" + key.second); it != spriteInfo.end())
         for (const auto& [k, v] : it->second.items())
            fr[k] = v;
      bytesByPart[key.second + " " + key.first] += (double)im.w * im.h * 4;
      if (!frames.count(key))
         order.push_back(key);
      frames[key].push_back(fr);
   }
   for (const nlohmann::json& e : emptyStates)
   {
      const std::pair<string, string> key { e.value("nome", ""s), e.value("tipo", ""s) };
      if (frames.count(key)) // parts never visible are left out
         frames[key].push_back({ { "valore", e.value("valore", 0.f) }, { "x", 0 }, { "y", 0 }, { "w", 0 }, { "h", 0 }, { "pagina", 0 }, { "u0", 0 }, { "v0", 0 }, { "u1", 0 }, { "v1", 0 } });
   }
   // Visible parts drawn by state with no pixel in any state (2026-12-02): completely behind other static parts in the baked
   // view (e.g. a bumper under a lamp and a sphere). Nothing of them can be seen, so no image is made; it is said in the log
   // and in play2d.json ("parti_nascoste"), to tell it apart from a bake that failed
   nlohmann::json hidden = nlohmann::json::array();
   {
      std::set<std::pair<string, string>> seen;
      for (const nlohmann::json& e : emptyStates)
      {
         const std::pair<string, string> key { e.value("nome", ""s), e.value("tipo", ""s) };
         if (frames.count(key) || !IsState(key.second) || !seen.insert(key).second)
            continue;
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
         {
            if (part->GetName() != key.first)
               continue;
            bool visible = false;
            switch (part->GetItemType())
            {
            case eItemBumper: visible = static_cast<Bumper*>(part)->m_d.m_visible; break;
            case eItemHitTarget: visible = static_cast<HitTarget*>(part)->m_d.m_visible; break;
            case eItemTrigger: visible = static_cast<Trigger*>(part)->m_d.m_visible; break;
            case eItemPlunger: visible = static_cast<Plunger*>(part)->m_d.m_visible; break;
            default: break;
            }
            if (visible)
            {
               hidden.push_back({ { "nome", key.first }, { "tipo", key.second }, { "motivo", "completamente dietro altre parti statiche nella vista cotta: nessun pixel visibile in nessuno stato" } });
               PLOGW << "Export2D: visible part '" << key.first << "' (" << key.second << ") is completely behind static parts in the baked view: no image in any state (nothing of it can be seen)";
            }
            break;
         }
      }
   }
   // Parts of the script for the 2D game (2026-12-06): which property turns a «script_rot» part, the image names of a
   // «script_img» part, and the parts baked INSIDE the flipper images (decorations the script turns with a flipper, listed
   // in the asset register of the flipper step): the game draws those with the flipper, never a second time on their own
   if (s_scriptParts.empty())
      FindScriptParts();
   std::set<string> withFlipper;
   {
      const nlohmann::json reg = ReadRegister();
      if (reg.contains("passi") && reg["passi"].contains("palette") && reg["passi"]["palette"].contains("oggetti"))
         for (const auto& [name, v] : reg["passi"]["palette"]["oggetti"].items())
            withFlipper.insert(name);
   }
   nlohmann::json parti = nlohmann::json::array();
   // R18H (07/12/2026): the final bake is a run of its own (step «esporta»): the poses of the game registry must be read
   // again here, otherwise the package would hold the images of the poses without saying which field and values they are.
   if (s_registroParti.empty())
      CostruisciRegistro();
   for (const auto& key : order)
   {
      nlohmann::json fr = frames[key];
      // R18H: a registry pose is ordered by its index (its «valore» is not a number on an axis: a part can have several fields)
      if (IsRegistroKind(key.second))
         std::stable_sort(fr.begin(), fr.end(), [](const nlohmann::json& a, const nlohmann::json& b) { return a.value("posa", 0) < b.value("posa", 0); });
      else
         std::stable_sort(fr.begin(), fr.end(), [](const nlohmann::json& a, const nlohmann::json& b) { return a["valore"].get<float>() < b["valore"].get<float>(); });
      // R20D: the glow sprite of each colour of this light, in its frame (the additive part VPX adds near the ball)
      if (key.second == "luce" && !baglioriJson.empty())
         for (nlohmann::json& f2 : fr)
         {
            const auto itb = baglioriJson.find(key.first + "#" + std::to_string(f2.value("colore", 0)));
            if (itb != baglioriJson.end())
               f2["bagliore"] = itb->second;
         }
      nlohmann::json pj = { { "nome", key.first }, { "tipo", key.second }, { "fotogrammi", fr } };
      // R20D (07/12/2026): a light the table script MOVES is baked where it stands in the .vpx and the 2D game translates
      // the image to the live position: «rif» is the centre and the halo height used in the bake, both projected with the
      // camera of the bake (the very one of the ball). The perspective of the translation is the only approximation.
      if (key.second == "luce" || key.second == "luce_alone")
      {
         if (!fr.empty() && fr[0].contains("rif") && fr[0]["rif"].is_array() && fr[0]["rif"].size() == 3)
         {
            pj["mobile"] = true;
            pj["rif"] = fr[0]["rif"];
         }
         // R20D2 (07/12/2026, director: the baked halo of a Glowball held the DRAWING of the table, tinted): a bulb light
         // whose modulate_vs_add is close to 1 does not ADD light, it MULTIPLIES what lies under it (light.cpp ~730:
         // REVSUBTRACT / INVSRC_COLOR, and fs_light.sc: result = under * (1 + atten * intensity * colour)). Its baked image
         // is therefore the table TIMES the halo and must not be drawn anywhere else: the part says «tinge» and the game
         // rebuilds the halo with the assets already in the package (fondo + the formula of VPX + k measured per colour).
         const Light* const lu = g_pplayer->m_ptable->GetLight(key.first);
         if (lu && lu->m_d.m_visible && lu->m_d.m_BulbLight && lu->m_d.m_modulate_vs_add >= 0.5f && !fr.empty() && fr[0].contains("rif"))
         {
            pj["tinge"] = true;
            pj["falloff"] = lu->m_d.m_falloff;
            pj["falloff_power"] = lu->m_d.m_falloff_power;
            pj["modula"] = lu->m_d.m_modulate_vs_add;
            if (key.second == "luce_alone")
               PLOGI << "Export2D: halo of the moving light '" << key.first << "' is baked but the game does NOT draw it (a light that tinges "
                        "carries the table it was baked on): declared limit";
         }
      }
      if (IsScriptKind(key.second))
      {
         for (const ScriptPart& sp : s_scriptParts)
            if (sp.part->GetName() == key.first)
            {
               if (key.second == "script_rot" && !sp.spinProp.empty())
                  pj["proprieta_giro"] = sp.spinProp;
               if (key.second == "script_img" && !sp.images.empty())
               {
                  pj["proprieta_immagine"] = sp.imageProp;
                  pj["immagini"] = sp.images;
               }
               pj["mostra_nascondi"] = sp.visible || sp.dropped;
               break;
            }
         if (withFlipper.count(key.first))
            pj["con_paletta"] = true;
      }
      // R21O (08/12/2026): a part the script (or the game registry) MOVES in X / Y / Z is baked at its REFERENCE POSE and the
      // 2D game TRANSLATES the image to the live position with the camera of the bake, as R20D does for the moving lights.
      // «rif» is where the image was baked: without it the game would not know from where to translate.
      if (IsScriptKind(key.second) || IsRegistroKind(key.second))
         for (const ParteMobile& m : s_mobili)
            if (m.part->GetName() == key.first)
            {
               pj["mobile"] = true;
               pj["rif"] = { m.rif[0], m.rif[1], m.rif[2] };
               break;
            }
      // R18H (07/12/2026): the numeric fields the poses of this part come from (game registry): name of the property, way it
      // is read (a line, or a turn on the circle) and the values of every pose. The 2D game reads the same property live.
      if (IsRegistroKind(key.second))
         for (const RegistroParte& rp : s_registroParti)
            if (rp.part->GetName() == key.first)
            {
               nlohmann::json campi = nlohmann::json::array();
               for (size_t k = 0; k < rp.campi.size(); k++)
               {
                  const RegistroCampo* const c = rp.campi[k];
                  std::vector<float> colonna;
                  for (const auto& v : rp.valori)
                     if (k < v.size())
                        colonna.push_back(v[k]);
                  const float passo = c->angolo ? 360.f / (float)std::max(c->pose, 1)
                                                : (c->pose > 1 ? (c->vmax - c->vmin) / (float)(c->pose - 1) : 1.f);
                  campi.push_back({ { "nome", c->prop }, { "modo", c->angolo ? "angolo" : "lineare" }, { "valori", colonna }, { "passo", passo } });
               }
               pj["campi"] = campi;
               break;
            }
      if (key.second == "trigger")
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
            if (part->GetItemType() == eItemTrigger && part->GetName() == key.first)
            {
               pj["animazione"] = TriggerAnimation(static_cast<Trigger*>(part));
               break;
            }
      parti.push_back(std::move(pj));
   }

   // Old 'sopra' layer (height threshold), kept for runtimes without the exact cover
   const float band = info.value("fascia_alto", 0.f);
   std::vector<uint8_t> sopra = rgba;
   for (size_t i = 0; i < N; i++)
      sopra[i * 4 + 3] = (height[i] > soglia && !empty[i]) ? 255 : 0;
   // The layer above the ball is erased under the images of moving parts (the live image replaces it), but NOT under the
   // images of script parts that are HIDDEN at the start (2026-12-02): they are not there when the game starts, so the
   // static surface they will cover must keep covering the ball (a reflection shown only on a hit had erased 37 323 px of a
   // big disc: the ball rolled over it). The editor does the same on import (ImportaCottura._restituisci_sopra).
   if (s_scriptParts.empty())
      FindScriptParts();
   std::set<string> hiddenAtStart;
   for (const ScriptPart& sp : s_scriptParts)
      if (sp.visible && !sp.startVisible)
         hiddenAtStart.insert(sp.part->GetName());
   size_t aboveBefore = 0, keptHidden = 0;
   for (size_t i = 0; i < N; i++)
      aboveBefore += sopra[i * 4 + 3] != 0;
   for (const Img& im : imgs)
      if (im.e.value("tipo", ""s) != "luce" && im.e.value("tipo", ""s) != "flasher")
      {
         const bool keep = IsScriptKind(im.e.value("tipo", ""s)) && hiddenAtStart.count(im.e.value("nome", ""s));
         for (int y = 0; y < im.h; y++)
            for (int x = 0; x < im.w; x++)
               if (im.px[((size_t)y * im.w + x) * 4 + 3])
               {
                  uint8_t& a = sopra[((size_t)(im.y0 + y) * W + im.e.value("x", 0) + x) * 4 + 3];
                  if (keep)
                     keptHidden += a != 0;
                  else
                     a = 0;
               }
      }
   {
      size_t aboveAfter = 0;
      for (size_t i = 0; i < N; i++)
         aboveAfter += sopra[i * 4 + 3] != 0;
      PLOGI << "Export2D: layer above the ball: " << aboveBefore << " px before erasing under moving parts, " << aboveAfter << " after (" << keptHidden
            << " px kept under " << hiddenAtStart.size() << " script parts hidden at the start)";
   }
   const int bandRows = (int)std::lround(H * band);
   for (int y = 0; y < std::min(bandRows, H); y++)
      for (int x = 0; x < W; x++)
         sopra[((size_t)y * W + x) * 4 + 3] = 0;

   // Top band: black (the cabinet above the table is not wanted; the backglass and the score display are drawn there)
   for (int y = 0; y < std::min(bandRows, H); y++)
      for (int x = 0; x < W; x++)
      {
         uint8_t* const px = &rgba[((size_t)y * W + x) * 4];
         px[0] = px[1] = px[2] = 0;
         px[3] = 255;
      }

   // Memory budget (owner 2026-11-28, D-030): the images the 2D game keeps in the graphics memory, summed and compared with
   // the limit of the target device (VPX_EXPORT2D_MEMORIA_MB, profile of the device). Over the limit the export stops and
   // says which parts weigh most: the quality is never lowered without telling it. Report: memoria.json (work folder)
   {
      const double MB = 1024.0 * 1024.0;
      double tex = (double)N * 4 * 2 + 128.0 * 128 * 4; // fondo + sopra + palla
      for (int h : pageH)
         tex += !imgs.empty() ? (double)LARG * h * 4 : 0.0;
      const double cpu = (double)N * 4 * 2; // distanza.bin + the CPU copy of the background (ball cover)
      std::map<string, double> byKind;
      for (const auto& [k, v] : bytesByPart)
         byKind[k.substr(0, k.find(' '))] += v;
      std::vector<std::pair<double, string>> heavy;
      for (const auto& [k, v] : bytesByPart)
         heavy.push_back({ v, k });
      std::sort(heavy.rbegin(), heavy.rend());
      double limit = 0.0;
      if (const char* const v = std::getenv("VPX_EXPORT2D_MEMORIA_MB"); v && *v)
         limit = std::atof(v);
      nlohmann::json m;
      m["formato_versione"] = 1;
      m["immagini_mb"] = tex / MB;
      m["cpu_mb"] = cpu / MB;
      m["fondo_px"] = { W, H };
      m["pagine_atlante"] = pageH.size();
      m["pagina_max_px"] = { LARG, PAG };
      m["limite_mb"] = limit;
      m["dentro_il_limite"] = limit <= 0.0 || tex / MB <= limit;
      for (const auto& [k, v] : byKind)
         m["per_tipo_mb"][k] = v / MB;
      for (size_t k = 0; k < heavy.size() && k < 20; k++)
         m["pezzi_piu_pesanti"].push_back({ { "pezzo", heavy[k].second }, { "mb", heavy[k].first / MB } });
      {
         std::ofstream f(s_folder / "memoria.json", std::ios::trunc);
         f << m.dump(2) << "\n";
      }
      PLOGI << "Export2D: memory of the 2D images " << tex / MB << " MB (" << pageH.size() << " atlas pages), CPU " << cpu / MB << " MB, limit " << (limit > 0.0 ? std::to_string(limit) + " MB" : "none"s);
      if (limit > 0.0 && tex / MB > limit)
      {
         for (size_t k = 0; k < heavy.size() && k < 10; k++)
            PLOGE << "Export2D: heavy part " << heavy[k].second << " " << heavy[k].first / MB << " MB";
         PLOGE << "Export2D: OVER THE MEMORY LIMIT (" << tex / MB << " > " << limit << " MB): final folder not written, see memoria.json";
         return false;
      }
      info["memoria_mb"] = tex / MB;
   }

   // Write the final folder
   const std::filesystem::path out = FinalFolder();
   std::error_code ec;
   std::filesystem::create_directories(out, ec);
   // R21A (08/12/2026): the depth maps of the poses of the moving parts go into the package next to everything else
   {
      double byteProf = 0.0;
      for (const auto& [sorgente, nome] : profDaCopiare)
      {
         std::vector<uint8_t> raw;
         if (FILE* const f = fopen(PathToUTF8(s_folder / sorgente).c_str(), "rb"))
         {
            if (fseek(f, 0, SEEK_END) == 0)
            {
               const long n = ftell(f);
               if (n > 0 && fseek(f, 0, SEEK_SET) == 0)
               {
                  raw.resize((size_t)n);
                  if (fread(raw.data(), 1, raw.size(), f) != raw.size())
                     raw.clear();
               }
            }
            fclose(f);
         }
         if (raw.empty())
         {
            PLOGE << "Export2D: depth of pose '" << sorgente << "' missing, not copied";
            continue;
         }
         WriteRaw(out / nome, raw);
         byteProf += (double)raw.size();
      }
      if (!profDaCopiare.empty())
         PLOGI << "Export2D: depth of " << profDaCopiare.size() << " poses of moving parts in the package (" << (long)(byteProf / 1024.0 / 1024.0) << " MB)";
   }
   // R21B (08/12/2026, director): the alpha of fondo.png is the SHAPE of the table: 255 where the table is, 0 where the
   // distance map is empty (the very rule that writes distanza.bin: 1e9 = nothing there). Play2D draws the background with
   // SRC_ALPHA / INVSRC_ALPHA over a black clear, so the picture is IDENTICAL where the table is (alpha 255) and black stays
   // black, but outside the table the alpha of the target stays 0: a glow disc of a light that tinges can therefore be drawn
   // with SRCBLEND = DST_ALPHA and add light ONLY on the table (in VPX a light cannot light what is not there). The colour is
   // not touched: byte for byte the same as before.
   {
      size_t vuoti = 0;
      for (size_t i = 0; i < rgba.size() / 4 && i < (size_t)N; i++)
         if (!(dist[i] <= 1e8f))
         {
            rgba[i * 4 + 3] = 0;
            vuoti++;
         }
      PLOGI << "Export2D: fondo.png with the shape of the table, alpha 0 on " << vuoti << " of " << N
            << " pixels (where the distance map is empty), 255 everywhere else";
   }
   bool ok = SavePng(out / "fondo.png", W, H, rgba.data()) && SavePng(out / "sopra.png", W, H, sopra.data()) && SavePng(out / "palla.png", 128, 128, ball.data());
   // R17H (07/12/2026): the TABLE T without the see-through parts, in the colour space of fondo.png. T is the capture of
   // the rest layer with the see-through parts skipped (Export2D.cpp:4841: the same rule of SkipPart, PartOpacity < 0.999,
   // i.e. the very thing the photo mode calls "O0"), tonemapped here with the same bloom and the same tonemap of fondo.png.
   // VPX draws pixel = t·B + (1 - t)·P: the OPAQUE ball B covers the table T, and the see-through part P (transmission t) is
   // blended over it. The bake without the ball is C0 = t·T + (1 - t)·P, so the colour of the plastic is
   //      V = C0 - t·T = (1 - t)·P
   // and the 2D pixel must be t·B + V. Only C0 and T are needed, so both come from this bake: no extra capture, the same
   // camera, the same lights, the same bloom and tonemap (R17H, director's report: the R17B veil C0 - T left (1 - t)·C0 in
   // the ball, i.e. the table still visible through it).
   std::vector<uint8_t> tsRgba; // T tonemapped: colour of fondo.png, 4 bytes per baked pixel
   {
      std::vector<uint8_t> tsRaw;
      if (ReadBinary(s_folder / "tavolo_senza_veli_colore.bin", tsRaw, N * 8))
      {
         std::vector<float> linTs(N * 3);
         for (size_t i = 0; i < N; i++)
         {
            const uint16_t* const c = reinterpret_cast<const uint16_t*>(tsRaw.data()) + i * 4;
            for (int k = 0; k < 3; k++)
               linTs[i * 3 + k] = HalfToFloat(c[k]);
         }
         if (bloomActive)
         {
            std::vector<float> tsBloom;
            BloomVPX(linTs.data(), W, H, bloomFpX, bloomFpY, bloomStrength, tsBloom);
            for (size_t i = 0; i < N * 3; i++)
               linTs[i] += tsBloom[i];
         }
         tsRgba.resize(N * 4);
         for (size_t i = 0; i < N; i++)
         {
            Tonemap(&linTs[i * 3], &tsRgba[i * 4]);
            tsRgba[i * 4 + 3] = 255;
         }
      }
      else
         PLOGE << "Export2D: tavolo_senza_veli_colore.bin missing or with the wrong size, the R17H plastic colour V is not written";
   }
   // R17I (07/12/2026): the same T in 8 bits sRGB (the very Tonemap above), so it can be compared with the O0 photo of the
   // photo test, which is written with the same exposure, tonemapper and bloom
   if (!tsRgba.empty())
      ok = ok && SavePng(out / "tavolo_senza_veli.png", W, H, tsRgba.data());
   for (size_t k = 0; k < atlas.size() && !imgs.empty(); k++)
      ok = ok && SavePng(out / (k ? "atlas_" + std::to_string(k) + ".png" : "atlas.png"s), LARG, pageH[k], atlas[k].data());
   for (size_t k = atlas.size(); k < 64; k++) // pages of an older, larger export
      std::filesystem::remove(out / ("atlas_" + std::to_string(k) + ".png"), ec);
   {
      std::ofstream f(out / "distanza.bin", std::ios::binary | std::ios::trunc);
      f.write(reinterpret_cast<const char*>(dist.data()), (std::streamsize)(N * sizeof(float)));
      ok = ok && (bool)f;
   }
   // Transparency map (2026-12-03; measured transmission since R16Z, 06/12/2026). distanza_opaca.bin: like distanza.bin,
   // but only the opaque surfaces (the ball under it is hidden). Two one-byte maps over the parts that lie between
   // distanza.bin and distanza_opaca.bin, both 255 where nothing covers the opaque top and 0 where something covers it
   // that is not a known see-through part (hidden, as before):
   //  - trasparenza.bin, what the BALL keeps: 254 * product of the measured per-part transmission T, for every see-through
   //    part in front of the opaque top. VPX draws the opaque ball first and blends every transparent part over it
   //    (R17B: see PartHidesBall), so the ball factor is the same measured T as the veil, and trasparenza.bin matches
   //    velo.bin;
   //  - velo.bin, what the TABLE keeps: 254 * product of the transmission T the renderer really draws, measured on a black
   //    and a white background (so the alpha of the image, the material opacity and the fresnel of the edges count).
   //    When a part was not measured, 1 - material opacity is used for it in both maps.
   int transparentPixels = 0;
   nlohmann::json velatiJson = nlohmann::json::array(); // R16Z_4 (07/12/2026): the veiled copies written in velati/
   std::filesystem::remove(out / "distanza_opaca.bin", ec);
   std::filesystem::remove(out / "trasparenza.bin", ec);
   if (haveOpaque && !seeThrough.empty())
   {
      // vis: what the BALL keeps through the parts (trasparenza.bin, the only file Play2D uses for the ball).
      // velo: what the TABLE behind the parts keeps (velo.bin: the true veil on the playfield and on the inserts, which
      // the next step R16Z_2 will use for the lights and the flashers). R16Z, 06/12/2026.
      std::vector<float> vis(N, 1.f);
      std::vector<float> velo(N, 1.f);
      std::vector<uint8_t> known(N, 0);
      for (SeeThrough& st : seeThrough) // not const: the measured transmission is loaded into it
      {
         const string& file = st.file;
         std::vector<uint8_t> rd;
         if (!ReadBinary(s_folder / file, rd, N * 4))
         {
            PLOGE << "Export2D: depth of a see-through part missing (" << file << "), skipped";
            continue;
         }
         // Measured transmission of this part (R16Z): T per pixel, rows as the captured colour. Missing or with a wrong
         // size: the part keeps the old guess 1 - material opacity, said loudly in the log.
         st.misurata = !st.trasmissione.empty() && ReadBinary(s_folder / st.trasmissione, st.T, N * 2);
         if (!st.trasmissione.empty() && !st.misurata)
            PLOGE << "Export2D: measured transmission missing (" << st.trasmissione << "), material opacity used for this part";
         PLOGI << "Export2D: see-through part '" << (st.file.empty() ? ""s : st.file) << "': "
               << (st.pallina ? "veils the ball (ball factor = "s + (st.misurata ? "measured T"s : "material opacity"s) + ")"s
                              : "the ball is drawn over it (ball factor 1)"s)
               << ", veil T " << (st.misurata ? "measured"s : "material opacity"s);
         for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
               const size_t i = (size_t)y * W + x;
               const float d = reinterpret_cast<const float*>(rd.data())[(size_t)(bottom ? H - 1 - y : y) * W + x];
               if (d < depOpaque[i] - 1e-6f)
               {
                  const float t = st.misurata ? reinterpret_cast<const uint16_t*>(st.T.data())[(size_t)(bottom ? H - 1 - y : y) * W + x] / 65535.f : 1.f - st.opacity;
                  const float tc = std::clamp(t, 0.f, 1.f);
                  velo[i] *= tc;                  // the part veils what is behind it (measured T)
                  if (st.pallina)
                     vis[i] *= tc;                // ... and hides the ball too
                  known[i] = 1;
               }
            }
      }
      std::vector<float> distOpaque(N);
      std::vector<uint8_t> trasp(N, 255);
      std::vector<uint8_t> traspVelo(N, 255); // velo.bin (R16Z): same map, but with the true veil measured on the table
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++)
         {
            const size_t i = (size_t)y * W + x;
            if (depOpaque[i] >= 0.999999f)
               distOpaque[i] = 1e9f;
            else
            {
               double p[3];
               point(x, y, gl ? depOpaque[i] * 2.0 - 1.0 : (double)depOpaque[i], p);
               distOpaque[i] = (float)sqrt((p[0] - cam[0]) * (p[0] - cam[0]) + (p[1] - cam[1]) * (p[1] - cam[1]) + (p[2] - cam[2]) * (p[2] - cam[2]));
            }
            if (dist[i] < distOpaque[i] - 0.5f) // something in front of the opaque top
            {
               trasp[i] = known[i] ? (uint8_t)std::lround(std::clamp(vis[i], 0.f, 1.f) * 254.f) : 0;
               traspVelo[i] = known[i] ? (uint8_t)std::lround(std::clamp(velo[i], 0.f, 1.f) * 254.f) : 0;
               transparentPixels += known[i] && trasp[i] > 0;
            }
         }
      {
         std::ofstream f(out / "distanza_opaca.bin", std::ios::binary | std::ios::trunc);
         f.write(reinterpret_cast<const char*>(distOpaque.data()), (std::streamsize)(N * sizeof(float)));
         ok = ok && (bool)f;
      }
      {
         std::ofstream f(out / "trasparenza.bin", std::ios::binary | std::ios::trunc);
         f.write(reinterpret_cast<const char*>(trasp.data()), (std::streamsize)N);
         ok = ok && (bool)f;
      }
      {
         // R16Z, 06/12/2026: the veil the see-through parts really put on what lies behind them, same layout as
         // trasparenza.bin (255 = nothing in front, 0 = covered by something that is not a known see-through part).
         // The next step (R16Z_2) uses it for the lights and the flashers drawn behind the plastic.
         std::ofstream f(out / "velo.bin", std::ios::binary | std::ios::trunc);
         f.write(reinterpret_cast<const char*>(traspVelo.data()), (std::streamsize)N);
         ok = ok && (bool)f;
      }
      // R17H (07/12/2026): the colour of the plastic V = C0 - t·T, written ONLY where a see-through part is in front of the
      // opaque top (trasparenza.bin 1..254, i.e. exactly the pixels where the ball is seen through a part). t is the same
      // map the ball uses (trasparenza/254), C0 is fondo.png and T is the tonemapped table without the see-through parts
      // (tsRgba above). Two 8-bit images (positive and negative part) because V can be negative: the ball is drawn OPAQUE
      // with the colour t·B + V, so neither the plastic nor the table behind it can show through it any more.
      if (!tsRgba.empty())
      {
         std::vector<uint8_t> piu(N * 4, 0), meno(N * 4, 0);
         int scritti = 0;
         for (size_t i = 0; i < N; i++)
         {
            const int tr = trasp[i];
            if (tr <= 0 || tr >= 255)
               continue; // no see-through part here: V is not used, kept 0
            const float t = (float)tr / 254.f;
            for (int k = 0; k < 3; k++)
            {
               const float d = (float)rgba[i * 4 + k] - t * (float)tsRgba[i * 4 + k];
               const int r = (int)lroundf(d);
               piu[i * 4 + k] = (uint8_t)std::clamp(r, 0, 255);
               meno[i * 4 + k] = (uint8_t)std::clamp(-r, 0, 255);
            }
            piu[i * 4 + 3] = meno[i * 4 + 3] = 255;
            scritti++;
         }
         ok = ok && SavePng(out / "plastica_piu.png", W, H, piu.data()) && SavePng(out / "plastica_meno.png", W, H, meno.data());
         PLOGI << "Export2D: R17H plastic colour V = C0 - t*T written for " << scritti << " pixels of see-through parts (plastica_piu.png / plastica_meno.png)";
      }
      // R16Z_4 (07/12/2026): the veiled copies of the images of the LIVE flashers, prepared HERE, where the veil and the camera of the bake
      // are already known, and written in the folder as velati/<image>.png: the game then loads them with the very same loader of the table
      // images, so on Android they get the same texture compression and its disk cache (a veiled copy costs what the original image costs,
      // instead of the 28.8 MB of plain RGBA that the owner's Redmi paid as +35 MB of PSS). Same rule as the game used until now: alpha x T
      // of the baked pixel where the texel falls (and RGB x T for an additive flasher), T from velo.bin, 0 = covered and not known = 1.
      {
         std::set<string> cotti; // flashers the bake already draws with a baked image or as a part of the script
         for (const nlohmann::json& pj : parti)
         {
            const string tipo = pj.value("tipo", ""s);
            if (tipo == "flasher" || tipo == "flasher_alone" || IsScriptKind(tipo))
               cotti.insert(pj.value("nome", ""s));
         }
         const auto project = [&VP, W, H](const Vertex3Ds& v, double& px, double& py) -> bool
         {
            double q[4];
            for (int j = 0; j < 4; j++)
               q[j] = v.x * VP[j] + v.y * VP[4 + j] + v.z * VP[8 + j] + VP[12 + j];
            if (fabs(q[3]) < 1e-12)
               return false;
            // R16Z_4: the very arithmetic of the game (Play2D::FlasherCornersBaked works in float after the projection), so that the texels
            // veiled here are exactly the ones the game would veil: a difference of one texel would show on the edges of the letters
            px = ((float)(q[0] / q[3]) + 1.f) * 0.5f * (float)W;
            py = (1.f - (float)(q[1] / q[3])) * 0.5f * (float)H;
            return true;
         };
         std::filesystem::create_directories(out / "velati", ec);
         for (IEditable* const part : g_pplayer->m_ptable->GetParts())
         {
            if (part->GetItemType() != eItemFlasher)
               continue;
            const Flasher* const fl = static_cast<const Flasher*>(part);
            const FlasherData& d = fl->m_d;
            if (!d.m_isVisible || d.m_renderMode != FlasherData::RenderMode::FLASHER || d.m_color == 0 || cotti.count(fl->GetName()))
               continue;
            Texture* const img = g_pplayer->m_ptable->GetImage(d.m_szImageA);
            if (!img)
               continue;
            Vertex3D_NoTex2 q[4];
            if (!fl->GetPlay2DQuad(q))
               continue;
            // The quad in baked pixels (camera of the bake) and the affine map texture coordinate -> pixel, exactly as the game computes it
            double X[4], Y[4], m[6];
            bool geo = true;
            for (int k = 0; k < 4 && geo; k++)
            {
               double fx, fy;
               geo = project(Vertex3Ds(q[k].x, q[k].y, q[k].z), fx, fy);
               X[k] = (double)(float)fx; // float, as the game: see the note in the projection above
               Y[k] = (double)(float)fy;
            }
            if (!geo || !FitAffinePix(X, Y, q, m))
            {
               PLOGW << "Export2D: flasher " << fl->GetName() << " not placed on the bake, its veiled copy is not written";
               continue;
            }
            const std::shared_ptr<const BaseTexture> src = img->GetRawBitmap(false, 0);
            if (!src || (src->m_format != BaseTexture::SRGBA && src->m_format != BaseTexture::RGBA) || !src->datac())
            {
               PLOGW << "Export2D: image " << img->GetName() << " of flasher " << fl->GetName() << " not readable, veiled copy not written";
               continue;
            }
            const int iw = (int)src->width(), ih = (int)src->height();
            if (iw <= 0 || ih <= 0)
               continue;
            const uint8_t* const sp = static_cast<const uint8_t*>(src->datac());
            std::vector<uint8_t> px((size_t)iw * (size_t)ih * 4);
            memcpy(px.data(), sp, px.size());
            const bool addBlend = d.m_addBlend != FlasherData::AB_NONE;
            int velati = 0;
            int minx = iw, maxx = -1, miny = ih, maxy = -1;
            for (int j = 0; j < ih; j++)
               for (int i = 0; i < iw; i++)
               {
                  uint8_t* const o = px.data() + ((size_t)j * (size_t)iw + (size_t)i) * 4;
                  if (o[3] == 0)
                     continue;
                  const double u = ((double)i + 0.5) / (double)iw, v = ((double)j + 0.5) / (double)ih;
                  const int bxp = (int)floor(m[0] * u + m[1] * v + m[2]), byp = (int)floor(m[3] * u + m[4] * v + m[5]);
                  if (bxp < 0 || byp < 0 || bxp >= W || byp >= H)
                     continue;
                  const uint8_t vv = traspVelo[(size_t)byp * W + bxp];
                  if (vv == 0 || vv >= 254)
                     continue; // nothing stands in front of this texel (0 = covered and not known: not a veil)
                  const float T = (float)vv / 254.f;
                  o[3] = (uint8_t)std::clamp((int)lroundf((float)o[3] * T), 0, 255);
                  if (addBlend)
                  {
                     o[0] = (uint8_t)std::clamp((int)lroundf((float)o[0] * T), 0, 255);
                     o[1] = (uint8_t)std::clamp((int)lroundf((float)o[1] * T), 0, 255);
                     o[2] = (uint8_t)std::clamp((int)lroundf((float)o[2] * T), 0, 255);
                  }
                  velati++;
                  minx = std::min(minx, i);
                  maxx = std::max(maxx, i);
                  miny = std::min(miny, j);
                  maxy = std::max(maxy, j);
               }
            if (velati == 0)
            {
               PLOGI << "Export2D: flasher " << fl->GetName() << " has no see-through plastic over its image, no veiled copy";
               continue;
            }
            string fname = img->GetName();
            for (char& c : fname)
               if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
                  c = '_';
            const std::filesystem::path rel = std::filesystem::path("velati") / (fname + ".png");
            if (!SavePng(out / rel, iw, ih, px.data()))
            {
               PLOGE << "Export2D: veiled copy of image " << img->GetName() << " not written";
               continue;
            }
            velatiJson.push_back({ { "flasher", fl->GetName() }, { "immagine", img->GetName() }, { "file", rel.generic_string() },
               { "texel", velati }, { "velati", { { "x0", minx }, { "y0", miny }, { "x1", maxx }, { "y1", maxy } } } });
            std::error_code szec;
            const auto sz = std::filesystem::file_size(out / rel, szec);
            PLOGI << "Export2D: veiled copy of image " << img->GetName() << " for flasher " << fl->GetName() << ": " << iw << 'x' << ih << ", "
                  << velati << " texels veiled, " << (szec ? 0 : (long long)sz) / 1024 << " KB";
         }
         PLOGI << "Export2D: " << velatiJson.size() << " veiled copies written in velati/";
      }
      PLOGI << "Export2D: transparency map written (" << seeThrough.size() << " see-through parts, " << transparentPixels << " pixels where the ball shows through; velo.bin with the measured veil)";
   }
   else
      PLOGI << "Export2D: no transparency map (" << (haveOpaque ? "no see-through parts" : "opaque depth not baked") << ")";
   nlohmann::json j;
   j["formato_versione"] = 1;
   j["larghezza"] = W;
   j["altezza"] = H;
   j["soglia_sopra"] = soglia;
   j["camera"] = { cam[0], cam[1], cam[2] };
   j["inv_vp"] = std::vector<double>(inv, inv + 16);
   j["z_vicino"] = gl ? -1.0 : 0.0;
   j["fascia_alto"] = band;
   if (transparentPixels > 0)
      // velo (R16Z, 06/12/2026): the same map with the veil the parts really put on what is behind them (measured T);
      // trasparenza.bin keeps only what the BALL keeps through them (the ball is drawn whole over them by VPX)
      j["trasparenza"] = { { "file", "trasparenza.bin" }, { "velo", "velo.bin" }, { "distanza_opaca", "distanza_opaca.bin" }, { "byte_pixel", 1 },
                           { "pezzi", seeThrough.size() }, { "pixel", transparentPixels },
                           // R17H (07/12/2026): colour of the plastic V = C0 - t*T (positive and negative part), the term the
                           // opaque ball is drawn with: pixel = t*B + V. Replaces the R17B velo_piu/velo_meno (C0 - T).
                           { "plastica_piu", "plastica_piu.png" }, { "plastica_meno", "plastica_meno.png" } };
   {
      // Screen layout chosen in Export 2D > Screen & Framing: embedded backglass / score view as parts (0..1) of the whole
      // screen, so the game puts them in the same place on any screen size (and keeps proportions with side bars)
      nlohmann::json sc;
      sc["fascia"] = band;
      const VPX::Window* const wnd = g_pplayer->m_renderer->m_renderDevice->m_outputWnd.empty() ? nullptr : g_pplayer->m_renderer->m_renderDevice->m_outputWnd[0];
      auto embedded = [&](const char* key, const VPX::RenderOutput& o)
      {
         if (o.GetMode() != VPX::RenderOutput::OM_EMBEDDED || !o.GetEmbeddedWindow() || !wnd || wnd->GetWidth() <= 0 || wnd->GetHeight() <= 0)
            return;
         int x, y;
         o.GetEmbeddedWindow()->GetPos(x, y);
         const double ww = wnd->GetWidth(), wh = wnd->GetHeight();
         sc[key] = { x / ww, y / wh, o.GetEmbeddedWindow()->GetWidth() / ww, o.GetEmbeddedWindow()->GetHeight() / wh };
      };
      embedded("backglass", g_pplayer->m_backglassOutput);
      embedded("punteggio", g_pplayer->m_scoreViewOutput);
      // R21M (08/12/2026, owner: «in tutti i tavoli mancano i tabelloni»). The score display of the table (the dot matrix
      // display coming from FlexDMD/UltraDMD/PinMAME, or the alphanumeric/segment display) is drawn LIVE by the 2D game in
      // a band at the top of the screen, OVER the table (the table keeps the whole screen, R21J). The band is written only
      // if a display source really answers during this bake: no source, no band, nothing is invented.
      if (!sc.contains("punteggio"))
      {
         SondaDisplay(); // the source only answers while the table plays: it was latched during the whole bake
         double ar = 0.0; // width / height of the display, so the band keeps its proportions on any screen
         int dw = 0, dh = 0;
         bool segs = false;
         if (DisplayTrovato(dw, dh, segs) && dw > 0 && dh > 0)
         {
            ar = (double)dw / (double)dh;
            PLOGI << "Export2D: score display of the table: " << (segs ? "SEGMENT display" : "DOT MATRIX DMD") << ' ' << dw << 'x' << dh;
         }
         else
         {
            // R21M: nothing answered in THIS run (the final export mostly poses the parts and does not play): take the
            // measure the asset bake wrote when it played the table
            std::ifstream fd(out / "display.json");
            int w = 0, h = 0, s = 0;
            if (fd >> w >> h >> s && w > 0 && h > 0)
            {
               dw = w;
               dh = h;
               segs = s != 0;
               ar = (double)dw / (double)dh;
               PLOGI << "Export2D: score display of the table (measured by the bake of the assets): " << (segs ? "SEGMENT display" : "DOT MATRIX DMD") << ' ' << dw
                     << 'x' << dh;
            }
         }
         if (ar > 0.0 && W > 0 && H > 0)
         {
            double wfrac = 0.60, xfrac = 0.20, yfrac = 0.01; // the band of the original: ~60% of the screen width, at the top
            double hfrac = wfrac * ((double)W / (double)H) / ar; // same proportions as the display
            // 19/12/2026 (owner, 7" portrait screen): when the table leaves a band at the top AND the backglass is shown in it,
            // the two go SIDE BY SIDE inside the band (before, the score display was drawn over the middle of the backglass and
            // hid most of it). Backglass on the left, as high as the band allows and with the proportions chosen for it in
            // Screen & Framing; score display in the space left on the right, with its own proportions, centered in the band.
            // The table area below the band is not touched. Without band or without backglass nothing changes.
            if (band > 0.f && sc.contains("backglass") && sc["backglass"].is_array() && sc["backglass"].size() == 4)
            {
               const double m = 0.01; // margin, part of the screen width / height
               const double bgAr = (double)sc["backglass"][2] * W / std::max(1e-6, (double)sc["backglass"][3] * H); // backglass width / height in pixels
               const double bandH = (double)band;
               double bh = std::max(0.0, bandH - 2.0 * m);
               double bw = bh * H * bgAr / W;
               if (bw > 0.5 - 2.0 * m) // the backglass never takes more than half of the width
               {
                  bw = 0.5 - 2.0 * m;
                  bh = bw * W / (bgAr * H);
               }
               const double bx = m, by = (bandH - bh) * 0.5;
               const double rx = bx + bw + m, rw = std::max(0.0, 1.0 - m - rx); // space left on the right
               double sw = rw, sh = sw * ((double)W / (double)H) / ar;
               if (sh > bandH - 2.0 * m) // too high for the band: the height decides
               {
                  sh = std::max(0.0, bandH - 2.0 * m);
                  sw = sh * ar * ((double)H / (double)W);
               }
               if (bh > 0.0 && bw > 0.0 && sw > 0.0 && sh > 0.0)
               {
                  sc["backglass"] = { bx, by, bw, bh };
                  xfrac = rx + (rw - sw) * 0.5;
                  yfrac = (bandH - sh) * 0.5;
                  wfrac = sw;
                  hfrac = sh;
                  PLOGI << "Export2D: backglass and score display side by side in the top band: backglass x " << bx << " y " << by << " w " << bw << " h " << bh;
               }
            }
            sc["punteggio"] = { xfrac, yfrac, wfrac, hfrac };
            PLOGI << "Export2D: live score display in the top band: x " << xfrac << " y " << yfrac << " w " << wfrac << " h " << hfrac << " of the screen";
         }
         else
            PLOGI << "Export2D: no score display source answered during the bake, no band at the top";
      }
      j["schermo"] = sc;
   }
   j["parti"] = parti;
   // R16Z_4 (07/12/2026): the veiled copies of the flasher images, made in the bake and loaded compressed by the game (velati/<image>.png)
   if (!velatiJson.empty())
      j["velati"] = velatiJson;
   if (!hidden.empty())
      j["parti_nascoste"] = hidden;
   j["pagine_atlante"] = pageH.size();
   // format number of the package (Play2DFormat.h): the 2D player warns when the package is newer than what it can read
   j["formato_play2d"] = Play2DFormat::PLAY2D_FORMAT;
   {
      std::ofstream f(out / "play2d.json", std::ios::trunc);
      f << j.dump(2) << "\n";
      ok = ok && (bool)f;
   }
   ok = ok && WriteWeight(out, parti, W, H, VP, sopra);
   ok = ok && WriteEditorInfo(out);
   ok = ok && WriteTablePack(out);
   ok = ok && WriteManifest(out); // last: it lists the files written above
   PLOGI << "Export2D: final 2D folder " << (ok ? "written to " : "NOT written (error) to ") << PathToUTF8(out) << " (" << imgs.size() << " images of " << parti.size() << " parts)";
   return ok;
}

// Pinball Editor 2D information (editor2d.json, 2026-11-28): a separate file that only the editor reads (the 2D player never
// opens it, so the usual export for phones and Raspberry is unchanged). It tells the editor how the table really behaves
// in VPX: the ball radius used in play (scripts can change it) and the exact static collision shapes with their height
// range (walls, rubbers, posts, ramp and wall floors), so the editor can rebuild the physics as VPX has it.
// Whole table export (format 3, 2026-11-28): every script property of every part, read through the part's own script
// interface with the list generated from the GPL part headers (Export2DProps.inc, genera_export2d_proprieta.py), plus the shape points and the materials.
// Same code for every table: the editor takes what it needs, no new VPX build for each new detail. Values only.
#include "Export2DProps.inc"

static nlohmann::json Colore(COLORREF c) { return { (int)(c & 0xFF), (int)((c >> 8) & 0xFF), (int)((c >> 16) & 0xFF) }; }

static nlohmann::json Proprieta(IDispatch* d, const wchar_t* const* nomi)
{
   nlohmann::json o = nlohmann::json::object();
   if (!d || !nomi)
      return o;
   for (const wchar_t* const* n = nomi; *n; n++)
   {
      DISPID id;
      LPOLESTR nome = const_cast<LPOLESTR>(*n);
      if (FAILED(d->GetIDsOfNames(IID_NULL, &nome, 1, 0, &id)))
         continue;
      DISPPARAMS nessuno = { nullptr, nullptr, 0, 0 };
      VARIANT v;
      VariantInit(&v);
      if (FAILED(d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYGET, &nessuno, &v, nullptr, nullptr)))
         continue;
      const string k = MakeString(*n);
      switch (V_VT(&v))
      {
      case VT_BOOL: o[k] = V_BOOL(&v) != VARIANT_FALSE; break;
      case VT_I1: o[k] = (int)V_I1(&v); break;
      case VT_UI1: o[k] = (int)V_UI1(&v); break;
      case VT_I2: o[k] = (int)V_I2(&v); break;
      case VT_UI2: o[k] = (int)V_UI2(&v); break;
      case VT_I4: o[k] = (int64_t)V_I4(&v); break;
      case VT_UI4: o[k] = (int64_t)V_UI4(&v); break;
      case VT_INT: o[k] = (int64_t)V_INT(&v); break;
      case VT_UINT: o[k] = (int64_t)V_UINT(&v); break;
      case VT_R4: o[k] = V_R4(&v); break;
      case VT_R8: o[k] = V_R8(&v); break;
      case VT_BSTR: o[k] = MakeString(V_BSTR(&v)); break;
      default: break; // objects and lists (balls, collections): not values
      }
      // only texts are freed here: objects may come back empty (no ball captured) and clearing them would crash
      if (V_VT(&v) == VT_BSTR)
         SysFreeString(V_BSTR(&v));
   }
   return o;
}

static const wchar_t* const* NomiDi(ItemTypeEnum it)
{
   switch (it)
   {
   case eItemSurface: return PROPS_Surface;
   case eItemFlipper: return PROPS_Flipper;
   case eItemTimer: return PROPS_Timer;
   case eItemPlunger: return PROPS_Plunger;
   case eItemTextbox: return PROPS_Textbox;
   case eItemBumper: return PROPS_Bumper;
   case eItemTrigger: return PROPS_Trigger;
   case eItemLight: return PROPS_Light;
   case eItemKicker: return PROPS_Kicker;
   case eItemDecal: return PROPS_Decal;
   case eItemGate: return PROPS_Gate;
   case eItemSpinner: return PROPS_Spinner;
   case eItemRamp: return PROPS_Ramp;
   case eItemDispReel: return PROPS_DispReel;
   case eItemLightSeq: return PROPS_LightSeq;
   case eItemPrimitive: return PROPS_Primitive;
   case eItemFlasher: return PROPS_Flasher;
   case eItemRubber: return PROPS_Rubber;
   case eItemHitTarget: return PROPS_HitTarget;
   case eItemPartGroup: return PROPS_PartGroup;
   default: return nullptr;
   }
}

static nlohmann::json Punti(const DragPointCurve& c)
{
   nlohmann::json a = nlohmann::json::array();
   for (const auto& dp : c.GetPoints())
   {
      nlohmann::json q = { { "p", { dp->GetX(), dp->GetY(), dp->GetZ(), dp->GetCalcHeight() } } };
      if (dp->IsSmooth())
         q["liscio"] = true;
      if (dp->m_slingshot)
         q["fionda"] = true;
      a.push_back(q);
   }
   return a;
}

static nlohmann::json DumpParts(PinTable* t)
{
   static const char* const TIPI[] = { "muro", "paletta", "timer", "molla", "testo", "bumper", "sensore", "luce", "kicker", "decalcomania",
      "cancello", "spinner", "rampa", "tavolo", "centro_luce", "punto", "collezione", "rullo", "sequenza_luci", "primitiva", "flasher",
      "gomma", "bersaglio", "palla", "gruppo" };
   nlohmann::json all = nlohmann::json::array();
   for (IEditable* part : t->GetParts())
   {
      const ItemTypeEnum it = part->GetItemType();
      nlohmann::json e;
      e["nome"] = part->GetName();
      e["tipo"] = (uint32_t)it < sizeof(TIPI) / sizeof(TIPI[0]) ? TIPI[it] : "altro";
      e["proprieta"] = Proprieta(part->GetIScriptable() ? part->GetIScriptable()->GetIDispatch() : nullptr, NomiDi(it));
      const DragPointCurve* c = nullptr;
      switch (it)
      {
      case eItemRamp: c = &static_cast<const Ramp*>(part)->m_curve; break;
      case eItemSurface: c = &static_cast<const Surface*>(part)->m_curve; break;
      case eItemRubber: c = &static_cast<const Rubber*>(part)->m_curve; break;
      case eItemTrigger: c = &static_cast<const Trigger*>(part)->m_curve; break;
      case eItemLight: c = &static_cast<const Light*>(part)->m_curve; break;
      case eItemFlasher: c = &static_cast<const Flasher*>(part)->m_curve; break;
      default: break;
      }
      if (c)
         e["punti"] = Punti(*c);
      if (it == eItemFlipper) // values the script does not show
      {
         const FlipperData& d = static_cast<const Flipper*>(part)->m_d;
         e["interno"] = { { "lunghezza_min_max", { d.m_FlipperRadiusMin, d.m_FlipperRadiusMax } }, { "fisica_propria", d.m_OverridePhysics } };
      }
      all.push_back(e);
   }
   return all;
}

static nlohmann::json DumpMaterials(PinTable* t)
{
   nlohmann::json a = nlohmann::json::array();
   for (const Material* m : t->GetMaterialList())
      a.push_back({ { "nome", m->m_name }, { "elasticita", m->m_fElasticity }, { "caduta_elasticita", m->m_fElasticityFalloff },
         { "attrito", m->m_fFriction }, { "dispersione_gradi", m->m_fScatterAngle }, { "colore", Colore(m->m_cBase) },
         { "opacity", m->m_fOpacity }, { "opacity_attiva", m->m_bOpacityActive } });
   return a;
}

static bool WriteEditorInfo(const std::filesystem::path& out)
{
   nlohmann::json j;
   j["formato_editor"] = 3;
   float radius = DEFAULT_BALL_SIZE;
   for (const Ball* b : g_pplayer->m_vball)
      if (b && b != s_bakeBall)
         radius = b->GetRadius();
   float ballMass = 1.f;
   for (const Ball* b : g_pplayer->m_vball)
      if (b && b != s_bakeBall)
         ballMass = b->m_hitBall.m_d.m_mass;
   j["pallina"] = { { "raggio", radius }, { "massa", ballMass } };
   // Physics values in play (format 2, 2026-11-28): only the numbers the table uses, so the editor can set its own engine
   // the same way. Units: VPX units (VPU, 50 VPU = 1 1/16 inch ball) and VPX time (VPT = 10 ms); angles in degrees.
   // 2026-12-18: loaded here so the flipper physics below can use it too
   const OriginalTable original;
   PinTable* const originalTable = original.Get();
   if (!originalTable)
      PLOGW << "Export2D: editor2d.json from the table in play (not loaded again from the file: values the script changes may differ between two exports)";
   {
      PinTable* const t = g_pplayer->m_ptable;
      const bool ovr = t->m_overridePhysics != 0;
      const Vertex3Ds& g = g_pplayer->m_physics->GetGravity();
      nlohmann::json fis;
      fis["unita"] = { { "lunghezza", "VPU" }, { "tempo", "VPT=10ms" }, { "vpu_per_mm", 50.0 / 26.9875 } };
      fis["pendenza_gradi"] = lerp(ovr ? t->m_fOverrideMinSlope : t->m_angletiltMin, ovr ? t->m_fOverrideMaxSlope : t->m_angletiltMax, t->m_globalDifficulty);
      fis["gravita_forza"] = ovr ? t->m_fOverrideGravityConstant : t->m_Gravity;
      fis["gravita_terra"] = GRAVITYCONST;
      fis["gravita"] = { g.x, g.y, g.z };
      fis["difficolta"] = t->m_globalDifficulty;
      // 2026-11-28 (D-031): what the Godot rewrite of the VPX physics needs to run the same way
      fis["profilo_fisico"] = g_pplayer->m_physics->GetPhysicProfile() == PhysicProfile::V10_9 ? "10.9" : "10.8";
      fis["dispersione_dura_gradi"] = RADTOANG(c_hardScatter);
      fis["vetro"] = { t->m_glassTopHeight, t->m_glassBottomHeight };
      fis["piano_implicito"] = g_pplayer->m_physics->IsPlayfieldImplicit();
      fis["piano"] = { { "attrito", ovr ? t->m_fOverrideContactFriction : t->m_friction }, { "elasticita", ovr ? t->m_fOverrideElasticity : t->m_elasticity },
         { "caduta_elasticita", ovr ? t->m_fOverrideElasticityFalloff : t->m_elasticityFalloff }, { "dispersione_gradi", ovr ? t->m_fOverrideScatterAngle : t->m_scatter } };
      nlohmann::json palette = nlohmann::json::array(), bumper = nlohmann::json::array(), fionde = nlohmann::json::array(), molle = nlohmann::json::array();
      for (const HitObject* ho : g_pplayer->m_physics->GetHitObjects())
      {
         if (!ho || !ho->m_editable)
            continue;
         if (ho->GetType() == eFlipper)
         {
            const FlipperMoverObject& ml = static_cast<const HitFlipper*>(ho)->m_flipperMover;
            // 2026-12-18: the physics values written in the .vpx (the flipper with the same name in the original table,
            // with its own collision shape): the script changes them in Init (e.g. nFozzy FlipperDeactivate sets
            // EOSTorque = EOSTorque * EOSReturn / Return) and the 2D game runs Init again, so it must start from the file
            const HitFlipper* const oh = original.Flipper(ml.m_pflipper->GetName());
            const FlipperMoverObject& m = oh ? oh->m_flipperMover : ml;
            const HitObject* const hf = oh ? static_cast<const HitObject*>(oh) : ho;
            const Flipper* const f = m.m_pflipper;
            const bool fo = f->m_d.m_OverridePhysics || (f->m_ptable->m_overridePhysicsFlipper && f->m_ptable->m_overridePhysics);
            palette.push_back({ { "parte", f->GetName() }, { "centro", { m.m_hitcircleBase.center.x, m.m_hitcircleBase.center.y } },
               { "raggio_base", m.m_hitcircleBase.radius }, { "raggio_punta", m.m_endradius }, { "lunghezza", m.m_flipperradius },
               { "angolo_inizio", RADTOANG(m.m_angleStart) }, { "angolo_fine", RADTOANG(m.m_angleEnd) },
               { "forza", m.GetStrength() }, { "ritorno", m.GetReturnRatio() }, { "massa", m.GetMass() },
               { "elasticita", hf->m_elasticity }, { "caduta_elasticita", hf->m_elasticityFalloff }, { "attrito", hf->m_friction },
               { "dispersione_gradi", RADTOANG(hf->m_scatter) }, { "salita_bobina", fo ? f->m_d.m_OverrideCoilRampUp : f->m_d.m_rampUp },
               { "smorzamento_fine", fo ? f->m_d.m_OverrideTorqueDamping : f->m_d.m_torqueDamping },
               { "angolo_smorzamento", fo ? f->m_d.m_OverrideTorqueDampingAngle : f->m_d.m_torqueDampingAngle } });
         }
         else if (ho->GetType() == eCircle && ho->m_editable->GetItemType() == eItemBumper && ho->m_enabled)
         {
            const Bumper* const b = static_cast<const Bumper*>(ho->m_editable);
            // 2026-12-17: "soglia" = the bumper threshold BumperHitCircle::Collide compares with (Bumper::m_d.m_threshold);
            // before it was the hit object's m_threshold, never set by Bumper::PhysicSetup (always 0)
            bumper.push_back({ { "parte", b->GetName() }, { "forza", b->m_d.m_force }, { "soglia", b->m_d.m_threshold }, { "dispersione_gradi", RADTOANG(ho->m_scatter) } });
         }
         else if (ho->GetType() == eLineSegSlingshot && ho->m_enabled)
         {
            const LineSegSlingshot* const l = static_cast<const LineSegSlingshot*>(ho);
            // "soglia" = hit threshold of the segment (events); "soglia_fionda" (2026-12-17) = the speed LineSegSlingshot::Collide
            // needs to kick (Surface::m_d.m_slingshot_threshold), which can differ (e.g. 3 against 2)
            fionde.push_back({ { "parte", ho->m_editable->GetName() }, { "p", { l->v1.x, l->v1.y, l->v2.x, l->v2.y } }, { "forza", l->m_force }, { "soglia", ho->m_threshold },
               { "soglia_fionda", l->m_psurface->m_d.m_slingshot_threshold } });
         }
      }
      for (IEditable* part : t->GetParts())
         if (part->GetItemType() == eItemPlunger)
         {
            const Plunger* const pl = static_cast<const Plunger*>(part);
            molle.push_back({ { "parte", part->GetName() }, { "velocita_lancio", pl->m_d.m_speedFire }, { "forza_meccanica", pl->m_d.m_mechStrength },
               { "corsa", pl->m_d.m_stroke }, { "riposo", pl->m_d.m_parkPosition }, { "trasferimento", pl->m_d.m_momentumXfer },
               { "dispersione_velocita", pl->m_d.m_scatterVelocity }, { "automatica", pl->m_d.m_autoPlunger } });
         }
      fis["palette"] = palette;
      fis["bumper"] = bumper;
      fis["fionde"] = fionde;
      fis["molle"] = molle;
      j["fisica"] = fis;
   }
   nlohmann::json urti = nlohmann::json::array();
   for (const HitObject* ho : g_pplayer->m_physics->GetHitObjects())
   {
      if (!ho || !ho->m_editable || !ho->m_enabled)
         continue;
      const string& name = ho->m_editable->GetName();
      const ItemTypeEnum it = ho->m_editable->GetItemType();
      nlohmann::json u;
      u["parte"] = name;
      u["z"] = { ho->m_hitBBox.zlow, ho->m_hitBBox.zhigh };
      u["elasticita"] = ho->m_elasticity;
      u["attrito"] = ho->m_friction;
      if (ho->m_elasticityFalloff != 0.f)
         u["caduta_elasticita"] = ho->m_elasticityFalloff;
      if (ho->m_scatter != 0.f)
         u["dispersione_gradi"] = RADTOANG(ho->m_scatter);
      switch (ho->GetType())
      {
      case eLineSeg:
      case eLineSegSlingshot:
      {
         const LineSeg* l = static_cast<const LineSeg*>(ho);
         u["tipo"] = ho->GetType() == eLineSegSlingshot ? "fionda" : "linea";
         u["p"] = { l->v1.x, l->v1.y, l->v2.x, l->v2.y };
         break;
      }
      case eCircle:
      {
         const HitCircle* c = static_cast<const HitCircle*>(ho);
         u["tipo"] = "cerchio";
         u["p"] = { c->center.x, c->center.y, c->radius };
         break;
      }
      case eJoint:
      {
         const HitLineZ* z = static_cast<const HitLineZ*>(ho);
         u["tipo"] = "punto";
         u["p"] = { z->m_xy.x, z->m_xy.y };
         break;
      }
      case eTriangle:
      {
         // floors (ramps, walls) and the sides of solid meshes (rubbers, primitives used as walls)
         const HitTriangle* t = static_cast<const HitTriangle*>(ho);
         if (t->m_normal.z >= 0.5f && (it == eItemRamp || it == eItemSurface))
            u["tipo"] = "pavimento";
         else if (fabsf(t->m_normal.z) < 0.5f && (it == eItemRubber || it == eItemPrimitive || it == eItemRamp))
            u["tipo"] = "parete";
         else
            continue;
         u["p"] = { t->m_rgv[0].x, t->m_rgv[0].y, t->m_rgv[0].z, t->m_rgv[1].x, t->m_rgv[1].y, t->m_rgv[1].z, t->m_rgv[2].x, t->m_rgv[2].y, t->m_rgv[2].z };
         break;
      }
      default: continue;
      }
      urti.push_back(u);
   }
   j["urti"] = urti;
   // Every other collision shape (format 3): wires of the wire ramps, polygons, moving parts, sensors... with its box
   nlohmann::json altri = nlohmann::json::array();
   static const char* const OT[] = { "nulla", "punto3d", "linea", "fionda", "punto", "cerchio", "paletta", "molla", "spinner", "palla",
      "poligono", "triangolo", "piano", "filo", "cancello", "testo", "rullo", "sequenza_luci", "primitiva", "bersaglio", "sensore", "kicker" };
   // 2026-12-17: the shapes are written in the order the static quadtree is BUILT from (PhysicsEngine constructor: the
   // colliders of each part, parts in table order, then the cabinet bounds), not in the order of the built tree
   // (GetHitObjects, reordered by the subdivision). The tree, hence the order in which a ball tests the shapes and
   // handles its contacts, depends on that order: a replay must build it from the same list to give the same numbers.
   vector<const HitObject*> ordine;
   for (IEditable* const pe : g_pplayer->m_ptable->GetParts())
      if (const IHitable* const ph = pe->GetIHitable())
         for (const HitObject* const ho : ph->GetHitObjects(false))
            if (ho && ho->GetType() != eBall)
               ordine.push_back(ho);
   const size_t nParti = ordine.size();
   for (const HitObject* const ho : g_pplayer->m_physics->GetCabinetHitObjects())
      ordine.push_back(ho);
   {
      // same set as the quadtree (no part edited live): otherwise the order of the tree, as before
      vector<const HitObject*> a(ordine.begin(), ordine.end()), b(g_pplayer->m_physics->GetHitObjects().begin(), g_pplayer->m_physics->GetHitObjects().end());
      std::sort(a.begin(), a.end());
      std::sort(b.begin(), b.end());
      if (a != b)
      {
         PLOGW << "Export2D: collider list of the parts differs from the quadtree (" << a.size() << " / " << b.size() << "): tree order kept";
         ordine.assign(g_pplayer->m_physics->GetHitObjects().begin(), g_pplayer->m_physics->GetHitObjects().end());
      }
      else
         j["ordine_urti"] = "costruzione";
   }
   for (size_t io = 0; io < ordine.size(); io++)
   {
      const HitObject* const ho = ordine[io];
      if (!ho)
         continue;
      const int ot = ho->GetType();
      nlohmann::json u;
      u["parte"] = ho->m_editable ? ho->m_editable->GetName() : string();
      if (j.contains("ordine_urti") && io >= nParti)
         u["mobile"] = true; // table edge made by the engine itself (PhysicsEngine::AddCabinetBoundingHitShapes)
      u["tipo"] = ot >= 0 && ot < (int)(sizeof(OT) / sizeof(OT[0])) ? OT[ot] : "altro";
      // 2026-12-18: a flipper collides only when m_flipperMover.m_enabled is set (HitFlipper::HitTest), which comes from
      // the flipper's Enabled property (Flipper::GetHitShapes); HitObject::m_enabled stays true. Export the one that counts
      // (AFM DivF has Enabled off in the .vpx: no collision in VPX).
      u["attivo"] = ot == eFlipper ? static_cast<const HitFlipper*>(ho)->m_flipperMover.m_enabled && ho->m_enabled : ho->m_enabled;
      u["box"] = { ho->m_hitBBox.left, ho->m_hitBBox.top, ho->m_hitBBox.zlow, ho->m_hitBBox.right, ho->m_hitBBox.bottom, ho->m_hitBBox.zhigh };
      u["elasticita"] = ho->m_elasticity;
      u["caduta_elasticita"] = ho->m_elasticityFalloff;
      u["attrito"] = ho->m_friction;
      u["dispersione_gradi"] = RADTOANG(ho->m_scatter);
      u["soglia"] = ho->m_threshold;
      u["eventi"] = ho->m_fe; // the shape fires hit events (drop targets: only the front hit plane does)
      // Role of the shape in VPX (m_ObjType, 2026-11-28 D-031): it changes the physics (sensors, kickers, targets, primitives)
      static const char* const RUOLO[] = { "nulla", "punto3d", "linea", "fionda", "punto", "cerchio", "paletta", "molla", "spinner", "palla",
         "poligono", "triangolo", "piano", "filo", "cancello", "testo", "rullo", "sequenza_luci", "primitiva", "bersaglio", "sensore", "kicker" };
      u["ruolo"] = (int)ho->m_ObjType >= 0 && (int)ho->m_ObjType < (int)(sizeof(RUOLO) / sizeof(RUOLO[0])) ? RUOLO[(int)ho->m_ObjType] : "altro";
      if (ot == eTrigger)
      {
         // sensors are line segments or circles (TriggerLineSeg / TriggerHitCircle): their geometry, as for the others
         if (const LineSeg* const l = dynamic_cast<const LineSeg*>(ho))
            u["p"] = { l->v1.x, l->v1.y, l->v2.x, l->v2.y };
         else if (const HitCircle* const c = dynamic_cast<const HitCircle*>(ho))
            u["p"] = { c->center.x, c->center.y, c->radius };
      }
      if (ot == e3DLine)
      {
         const HitLine3D* l = static_cast<const HitLine3D*>(ho);
         u["p"] = { l->GetV1().x, l->GetV1().y, l->GetV1().z, l->GetV2().x, l->GetV2().y, l->GetV2().z };
      }
      else if (ot == e3DPoly)
      {
         const Hit3DPoly* q = static_cast<const Hit3DPoly*>(ho);
         nlohmann::json pp = nlohmann::json::array();
         for (int i = 0; i < q->GetVertexCount(); i++)
            pp.push_back({ q->GetVertices()[i].x, q->GetVertices()[i].y, q->GetVertices()[i].z });
         u["p"] = pp;
         u["normale"] = { q->GetNormal().x, q->GetNormal().y, q->GetNormal().z };
      }
      else if (ot == eTriangle)
      {
         const HitTriangle* q = static_cast<const HitTriangle*>(ho);
         u["p"] = { q->m_rgv[0].x, q->m_rgv[0].y, q->m_rgv[0].z, q->m_rgv[1].x, q->m_rgv[1].y, q->m_rgv[1].z, q->m_rgv[2].x, q->m_rgv[2].y, q->m_rgv[2].z };
         u["normale"] = { q->m_normal.x, q->m_normal.y, q->m_normal.z };
      }
      else if (ot == eLineSeg || ot == eLineSegSlingshot)
      {
         const LineSeg* l = static_cast<const LineSeg*>(ho);
         u["p"] = { l->v1.x, l->v1.y, l->v2.x, l->v2.y };
      }
      else if (ot == eCircle)
      {
         const HitCircle* c = static_cast<const HitCircle*>(ho);
         u["p"] = { c->center.x, c->center.y, c->radius };
      }
      else if (ot == eJoint)
      {
         const HitLineZ* z = static_cast<const HitLineZ*>(ho);
         u["p"] = { z->m_xy.x, z->m_xy.y };
      }
      altri.push_back(u);
   }
   j["urti_tutti"] = altri;
   // 2026-12-06 (R16C): the table as written in the .vpx, loaded again from its file (LoadOriginalTable) with its collision
   // shapes, for the values below that the script changes while the table plays (moved parts, lamp filaments warming up,
   // timers, display digits): this way the same table always gives the same editor2d.json, export after export
   // (the original table is loaded above, before the physics block)
   // Parts the table script changes (2026-11-29): which properties, and their state at the start of the game. The images
   // of the shown / hidden ones are in the sprites («tipo» script, valore 0 hidden, 1 shown)
   {
      if (s_scriptParts.empty())
         FindScriptParts();
      nlohmann::json ps = nlohmann::json::array();
      for (const ScriptPart& sp : s_scriptParts)
      {
         nlohmann::json pr = nlohmann::json::array();
         if (sp.visible)
            pr.push_back("Visible");
         if (sp.dropped)
            pr.push_back("IsDropped");
         if (sp.collidable)
            pr.push_back("Collidable");
         nlohmann::json q = { { "nome", sp.part->GetName() }, { "proprieta", pr }, { "visibile", sp.startVisible }, { "abbassato", sp.startDropped },
            { "solido", sp.startCollidable } };
         // 2026-12-01: what the script moves (start values), image names it writes, the part's turning axis and pivot
         if (!sp.moved.empty())
         {
            // 2026-12-06 (R16C): the values written in the .vpx, read from the part with the same name of the original table
            // (a script timer can be moving the part in play while exporting)
            IEditable* const op = originalTable ? originalTable->GetElementByName(sp.part->GetName().c_str()) : nullptr;
            nlohmann::json mv = nlohmann::json::object();
            for (const auto& [mp, v0] : sp.startMoved)
               mv[mp] = op ? GetFloatProp(op, mp) : v0;
            q["mosso"] = mv;
            if (!sp.spinProp.empty())
               q["gira"] = sp.spinProp;
         }
         if (!sp.images.empty())
         {
            q["immagini"] = sp.images;
            q["immagine_proprieta"] = sp.imageProp;
            q["immagine_avvio"] = sp.startImage;
         }
         if (sp.part->GetItemType() == eItemPrimitive)
         {
            const Vertex3Ds& pp = static_cast<Primitive*>(sp.part)->m_d.m_vPosition;
            q["perno"] = { pp.x, pp.y, pp.z };
         }
         ps.push_back(q);
      }
      j["pezzi_script"] = ps;
   }
   {
      // 2026-12-06: properties of the table as written in the .vpx (the played copy changes while the script runs:
      // lamp filaments warming up, timers, display digits, parts moved by timers), so the same table always gives the
      // same file. R16C: the original table loaded above, the table in play only if it is not available
      PinTable* const t = originalTable ? originalTable : DesignTable();
      j["tavolo"] = { { "proprieta", Proprieta(t->GetIDispatch(), PROPS_PinTable) }, { "bordi", { t->m_left, t->m_top, t->m_right, t->m_bottom } } };
      j["elementi"] = DumpParts(t);
      j["materiali"] = DumpMaterials(t);
   }
   std::ofstream f(out / "editor2d.json", std::ios::trunc);
   f << j.dump() << "\n";
   PLOGI << "Export2D: editor information written (" << urti.size() << " collision shapes, ball radius " << radius << ")";
   return (bool)f;
}

static void FinishSprites()
{
   for (auto& [passo, json] : s_spritesJson)
   {
      std::ofstream f(s_folder / ("sprite_" + passo + ".json"), std::ios::trunc);
      f << json << "\n  ]\n}\n";
   }
   UpdateRegister();
   if (bgfx::isValid(s_sColorTex))
      bgfx::destroy(s_sColorTex);
   if (bgfx::isValid(s_sDepthTex))
      bgfx::destroy(s_sDepthTex);
   s_sColorTex = s_sDepthTex = BGFX_INVALID_HANDLE;
   ForzaDinamica(nullptr); // R21K: «Static Rendering» given back to the part that had it turned off for its image
   s_onlyPart = nullptr;
   s_forceDepth = false;
   s_drawn.clear();
   for (Light* light : s_lights)
      light->m_export2DIntensity = -1.f;
   for (const ScriptPart& sp : s_scriptParts)
   {
      if (sp.visible)
         SetBoolProp(sp.part, L"Visible", sp.startVisible);
      if (sp.dropped)
         SetBoolProp(sp.part, L"IsDropped", sp.startDropped);
   }
   PLOGI << "Export2D: sprites saved (" << s_jobs.size() << ")";
   if (g_pplayer)
      g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
}

bool IsBakingSprites() { return s_onlyPart != nullptr; }

bool ForceDepthWrite() { return s_forceDepth; }

bool IsBakingLight() { return s_onlyPart != nullptr && s_onlyPart->GetItemType() == eItemLight; }

// Parts entirely ABOVE THE GLASS of the table (2026-11-28): a VR room (roof, walls), a topper or a cabinet top are not
// part of the playfield picture. Seen from the front view used for the editor and the 2D game (flat, from above) the
// roof of a VR room covered the whole table (seen on a study table). Same rule for every table: lowest point of the part's
// bounding vertices higher than the top of the glass -> never drawn while baking.
static std::unordered_map<const IEditable*, bool> s_aboveGlass;
static bool AboveGlass(IEditable* part)
{
   const auto it = s_aboveGlass.find(part);
   if (it != s_aboveGlass.end())
      return it->second;
   bool above = false;
   if (g_pplayer && g_pplayer->m_ptable && part->GetItemType() != eItemBall)
   {
      vector<Vertex3Ds> bounds;
      part->GetBoundingVertices(bounds, nullptr);
      if (!bounds.empty())
      {
         float zmin = FLT_MAX;
         for (const Vertex3Ds& v : bounds)
            zmin = std::min(zmin, v.z);
         above = zmin > std::max(g_pplayer->m_ptable->m_glassTopHeight, g_pplayer->m_ptable->m_glassBottomHeight);
         if (above)
            PLOGI << "Export2D: '" << part->GetName() << "' is above the glass (lowest point " << zmin << "), not baked";
      }
   }
   s_aboveGlass[part] = above;
   return above;
}

// Flat known background behind the part being measured (R16Z, 06/12/2026). While baking a sprite the part is drawn over
// the WHOLE static prepass, which RenderView composites every frame, so the backdrop colour of the table cannot be used.
// A new pass on the same render target is opened here (Clear commands are sorted first inside their pass, see
// RenderPass::SortCommands) and its colour cleared to black or white, keeping the depth buffer: the part is still depth
// tested against the table. Called from SkipPart, i.e. after the prepass compose and right before the parts of the frame.
// The pass name is checked so that a re-accumulating prepass ("PreRender Draw") is never cleared.
static void ApplyBakingBackground()
{
   if (s_bgKind == 0 || s_bgApplied || g_pplayer == nullptr || g_pplayer->m_renderer == nullptr)
      return;
   RenderDevice* const rd = g_pplayer->m_renderer->m_renderDevice;
   RenderPass* const pass = rd != nullptr ? rd->GetCurrentPass() : nullptr;
   if (pass == nullptr || pass->m_rt == nullptr)
      return;
   if (pass->m_name.rfind("Render Scene", 0) != 0)
   {
      PLOGE << "Export2D: pass '" << pass->m_name << "' is not the scene pass, no flat background for the see-through measurement";
      return;
   }
   RenderTarget* const rt = pass->m_rt;
   rd->SetRenderTarget("Export2D see-through background"s, rt, true, true);
   rd->Clear(clearType::TARGET, s_bgKind == 1 ? 0xFF000000 : 0xFFFFFFFF); // colour only: the depth of the table stays
   s_bgApplied = true;
}

bool SkipPart(IEditable* part)
{
   if (s_enabled == 1 && !s_spriteStarted && ParteDelRegistro(part))
   {
      LogToltaDalFondo(part);
      return true; // R18H: a part with poses of the game registry is not in the static prepass either (no double image)
   }
   if (s_enabled == 1 && AboveGlass(part))
      return true;
   if (s_fotoNascondi && PartOpacity(part) < 0.999f)
      return true; // R17A photo test: the ball «all'aperto», with nothing that could veil it in front
   if (s_bgKind != 0 && !s_bgApplied)
      ApplyBakingBackground(); // see-through measurement: the part must be drawn over black or white (R16Z)
   return s_onlyPart != nullptr && std::find(s_drawn.begin(), s_drawn.end(), part) == s_drawn.end();
}

// Step 'misura' (Export 2D > Screen & Framing > Fit): the playfield fills the screen width, its bottom on the bottom edge
// and its top right under the wanted band (0 = the table takes the whole height, the backglass goes over its top). The
// viewer height is searched for that: higher = flatter and longer table. When even the flattest view leaves space, it
// becomes the band; when the most 3D view (30 cm) is still too long, the table fills the height (bars on the sides).
static void Measure()
{
   PinTable* const t = g_pplayer->m_ptable;
   const Settings& st = t->GetSettings();
   const VPX::Window* const wnd = g_pplayer->m_renderer->m_renderDevice->m_outputWnd[0];
   const float screenAspect = (float)wnd->GetWidth() / (float)std::max(1, wnd->GetHeight());
   float wantedBand = 0.f;
   if (const char* const v = std::getenv("VPX_EXPORT2D_FASCIA"); v && *v)
      wantedBand = clamp((float)atof(v), 0.f, 0.4f);
   vec3 playerPos(st.GetPlayer_ScreenPlayerX(), st.GetPlayer_ScreenPlayerY(), st.GetPlayer_ScreenPlayerZ());
   // Raised parts over the playfield (ramps, walls, toys at the back): they make the top of the table on screen.
   // Big primitives (wider than 60% of the table: cabinet, hood, side rails) are left out
   vector<Vertex3Ds> raised;
   // R21J (08/12/2026): vertices of the parts the renderer really DRAWS, with no width limit (the table itself may be a
   // single primitive wider than 60 % of its declared width) and with the same z range. They give the rectangle the fit
   // shrinks to; a part that is not drawn (invisible playfield plane, see-through material, hidden primitive) is not
   // part of the table on screen and must not widen it.
   vector<Vertex3Ds> shown;
   const bool diag = getenv("VPX_EXPORT2D_DIAG") != nullptr;
   for (IEditable* part : t->GetParts())
   {
      vector<Vertex3Ds> b;
      part->GetBoundingVertices(b, nullptr);
      if (b.empty())
         continue;
      float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f, bz0 = 1e9f, bz1 = -1e9f;
      for (const Vertex3Ds& v : b)
      {
         bx0 = std::min(bx0, v.x);
         bx1 = std::max(bx1, v.x);
         by0 = std::min(by0, v.y);
         by1 = std::max(by1, v.y);
         bz0 = std::min(bz0, v.z);
         bz1 = std::max(bz1, v.z);
      }
      const bool big = part->GetItemType() == eItemPrimitive && bx1 - bx0 > 0.6f * (t->m_right - t->m_left);
      const bool drawn = PartShown(part);
      int usati = 0, fuori = 0, bassi = 0;
      for (const Vertex3Ds& v : b)
         if (v.x >= t->m_left && v.x <= t->m_right && v.y >= t->m_top && v.y <= t->m_bottom && v.z >= 0.f && v.z < 400.f)
         {
            usati++;
            if (!big)
               raised.push_back(v);
            if (drawn)
               shown.push_back(v);
         }
         else if (v.x < t->m_left || v.x > t->m_right || v.y < t->m_top || v.y > t->m_bottom)
            fuori++;
         else
            bassi++;
      if (diag)
         PLOGI << "Export2D: diag part '" << part->GetName() << "' tipo " << (int)part->GetItemType() << " disegnato " << (drawn ? "si" : "no")
               << " opacita " << PartOpacity(part) << " tavolo x " << bx0 << ".." << bx1 << " y " << by0 << ".." << by1 << " z " << bz0 << ".." << bz1
               << " | vertici usati " << usati << " fuori dai bordi " << fuori << " fuori da z " << bassi << (big ? " PRIMITIVA LARGA" : "")
               << " nel riquadro da " << (drawn ? "si" : "no");
   }
   // R21J test switch: VPX_EXPORT2D_RIQUADRO=0 keeps the declared rectangle only (the fit as it was before R21J), so
   // the two framings can be measured with the same program
   const char* const riquadro = std::getenv("VPX_EXPORT2D_RIQUADRO");
   const bool shrinkGeometry = !(riquadro && *riquadro == '0');
   float geoRect[3] = { 0.f, 0.f, 0.f }; // geometry rectangle of the last bounds() call, for the log
   // Playfield rectangle on screen, in clip space of the table area under a band (same layout as RenderView)
   // 'shrink' = false gives the rectangle as declared by the table, without the geometry correction (for the log)
   auto bounds = [&](float band, float& x0, float& x1, float& y0, float& y1, bool shrink = true)
   {
      ViewSetup vs = t->mViewSetups[BG_FULLSCREEN];
      const float aspect = screenAspect / (1.f - band);
      // R21J (08/12/2026): the fit measured here describes the 'whole table, no stretch' window autofit (autofit 3).
      // Measured on Pokemon, that camera is 1.43 times wider than the picture the renderer really draws when the table
      // keeps its own view setup (CabinetAutofitMode 0, see core/player.cpp:1030), so this fit alone cannot fill the
      // screen. The framing that really fills it is computed from the camera of the bake itself (the view and proj
      // written in fondo.json): vedi strumenti/stato_inquadratura.py e esporta_2d.sh (INQUADRA=1).
      vs.SetWindowAutofit(t, playerPos, aspect, st.GetPlayer_CabinetAutofitPos(), false, true, [](string) { });
      ModelViewProj mvp;
      vs.ComputeMVP(t, aspect, false, mvp);
      x0 = y0 = 1e9f;
      x1 = y1 = -1e9f;
      for (const Vertex3Ds& c : { Vertex3Ds(t->m_left, t->m_top, 0.f), Vertex3Ds(t->m_right, t->m_top, 0.f), Vertex3Ds(t->m_left, t->m_bottom, 0.f), Vertex3Ds(t->m_right, t->m_bottom, 0.f) })
      {
         Vertex3Ds p = c;
         mvp.GetModelViewProj(0).MultiplyVector(p);
         x0 = std::min(x0, p.x);
         x1 = std::max(x1, p.x);
         y0 = std::min(y0, p.y);
         y1 = std::max(y1, p.y);
      }
      // Only the top (sides and bottom stay the playfield edges): 95th percentile of the raised parts, so a few tall
      // pieces (invisible walls, light bars, posts of the cabinet) do not leave the cabinet visible above the table
      vector<float> xs, ys;
      xs.reserve(shown.size());
      ys.reserve(shown.size());
      // The top edge: 97th percentile of the RAISED parts (unchanged)
      vector<float> raisedY;
      raisedY.reserve(raised.size());
      for (const Vertex3Ds& v : raised)
      {
         Vertex3Ds p = v;
         mvp.GetModelViewProj(0).MultiplyVector(p);
         raisedY.push_back(p.y);
      }
      if (!raisedY.empty())
      {
         const size_t k = (raisedY.size() * 97) / 100;
         std::nth_element(raisedY.begin(), raisedY.begin() + (ptrdiff_t)std::min(k, raisedY.size() - 1), raisedY.end());
         y1 = std::max(y1, raisedY[std::min(k, raisedY.size() - 1)]);
      }
      // The sides and the bottom: the parts the renderer draws (R21J)
      for (const Vertex3Ds& v : shown)
      {
         Vertex3Ds p = v;
         mvp.GetModelViewProj(0).MultiplyVector(p);
         xs.push_back(p.x);
         ys.push_back(p.y);
      }
      // R21J (08/12/2026, owner's decision: il tavolo riempie lo schermo). The rectangle above is the one DECLARED by
      // the table (properties Width / Height, m_left = m_top = 0), and on some tables it is much bigger than the geometry
      // that is really there: on Pokemon the table took only x 15-85 % and y 0-71 % of the screen, the rest being empty
      // (the room of the view). The vertices already collected for the raised parts (same filters: no primitive wider
      // than 60 % of the table, z in [0,400), inside the declared edges) are projected here in the same clip space and
      // their 0.5 / 99.5 percentiles SHRINK the rectangle towards the geometry. Only smaller, never bigger, and the top
      // edge is left as it is (the 97th percentile above), so a table whose geometry already fills its declared edges
      // (MIB, Attack on Titan, Mandalorian) keeps the framing it has today.
      if (shrink && shrinkGeometry && xs.size() > 1)
      {
         auto percentile = [](vector<float> v, const float p)
         {
            const size_t i = (size_t)std::clamp<float>((float)(v.size() - 1) * p, 0.f, (float)(v.size() - 1));
            std::nth_element(v.begin(), v.begin() + (ptrdiff_t)i, v.end());
            return v[i];
         };
         const float gx0 = percentile(xs, 0.005f), gx1 = percentile(xs, 0.995f), gy0 = percentile(ys, 0.005f);
         geoRect[0] = gx0;
         geoRect[1] = gx1;
         geoRect[2] = gy0;
         if (gx0 > x0)
            x0 = gx0; // the table starts further right than the declared edge
         if (gx1 < x1)
            x1 = gx1; // and ends further left
         if (gy0 > y0)
            y0 = gy0; // its bottom is above the declared bottom (the house is not the table)
      }
   };
   // Free space left in the table area when the table fills the width (negative: the table is taller than the area)
   auto spare = [&](float band)
   {
      float x0, x1, y0, y1;
      bounds(band, x0, x1, y0, y1);
      return (1.f - band) * (1.f - (y1 - y0) / (x1 - x0));
   };
   // Viewer height: lower = more 3D and shorter table (wide screens), higher = flatter and longer table (tall screens)
   constexpr float Z_MIN = 30.f, Z_MAX = 150.f; // beyond ~2.5 m VPX shows the sky
   playerPos.z = Z_MIN;
   if (spare(wantedBand) > 0.f)
   {
      playerPos.z = Z_MAX;
      if (spare(wantedBand) < 0.f)
      {
         float lo = Z_MIN, hi = Z_MAX;
         for (int i = 0; i < 24; i++)
         {
            playerPos.z = 0.5f * (lo + hi);
            (spare(wantedBand) > 0.f ? lo : hi) = playerPos.z;
         }
         playerPos.z = hi; // the table just fills the height (never a gap at the top)
      }
   }
   // Band: the wanted one, plus the space the flattest view could not fill
   float band = wantedBand;
   for (int i = 0; i < 12; i++)
   {
      const float s = spare(band);
      if (s <= 0.001f)
         break;
      band = std::min(band + s, 0.4f);
   }
   float x0, x1, y0, y1;
   bounds(band, x0, x1, y0, y1);
   const bool fillHeight = (y1 - y0) > (x1 - x0) * 1.0005f;
   const float zoom = fillHeight ? 2.f / (y1 - y0) : 2.f / (x1 - x0);
   const float moveX = -zoom * (x0 + x1) * 0.25f; // centered (the move is in half area units, see RenderView)
   const float moveY = (-1.f - zoom * y0) * 0.5f;  // playfield bottom on the bottom edge
   PLOGI << "Export2D: fit bounds x " << x0 << " " << x1 << " y " << y0 << " " << y1 << " band " << band << " viewer " << playerPos.z;
   if (diag) // R21J: which part lands where on the screen with the view of the fit (VPX_EXPORT2D_DIAG=1)
   {
      ViewSetup vs = t->mViewSetups[BG_FULLSCREEN];
      const float aspect = screenAspect / (1.f - band);
      vs.SetWindowAutofit(t, playerPos, aspect, st.GetPlayer_CabinetAutofitPos(), false, true, [](string) { });
      ModelViewProj mvp;
      vs.ComputeMVP(t, aspect, false, mvp);
      for (IEditable* part : t->GetParts())
      {
         vector<Vertex3Ds> b;
         part->GetBoundingVertices(b, nullptr);
         float px0 = 1e9f, px1 = -1e9f, py0 = 1e9f, py1 = -1e9f;
         for (const Vertex3Ds& v : b)
         {
            if (v.x < t->m_left || v.x > t->m_right || v.y < t->m_top || v.y > t->m_bottom || v.z < 0.f || v.z >= 400.f)
               continue;
            Vertex3Ds q = v;
            mvp.GetModelViewProj(0).MultiplyVector(q);
            px0 = std::min(px0, q.x);
            px1 = std::max(px1, q.x);
            py0 = std::min(py0, q.y);
            py1 = std::max(py1, q.y);
         }
         if (px0 > px1)
            continue;
         PLOGI << "Export2D: diag clip part '" << part->GetName() << "' tipo " << (int)part->GetItemType() << " disegnato "
               << (PartShown(part) ? "si" : "no") << " clip x " << px0 << ".." << px1 << " y " << py0 << ".." << py1;
      }
   }
   { // R21J: the declared rectangle (what the fit used before this change) next to the one really used
      float dx0, dx1, dy0, dy1;
      bounds(band, dx0, dx1, dy0, dy1, false);
      PLOGI << "Export2D: table rectangle declared x " << dx0 << " " << dx1 << " y " << dy0 << " " << dy1 << ", geometry x " << geoRect[0] << " "
            << geoRect[1] << " y " << geoRect[2] << ", used x " << x0 << " " << x1 << " y " << y0 << " " << y1 << " (never bigger than the declared one)";
   }
   nlohmann::json j = { { "fascia", band }, { "zoom", zoom }, { "sposta_x", moveX }, { "sposta_y", moveY }, { "altezza_occhio", playerPos.z },
      { "riempie", fillHeight ? "altezza" : "larghezza" }, { "limiti", { x0, x1, y0, y1 } } }; // limiti: the table in the area (clip space, before zoom and move)
   std::error_code ec;
   std::filesystem::create_directories(s_folder, ec);
   std::ofstream f(s_folder / "misura.json", std::ios::trunc);
   f << j.dump(2) << "\n";
   PLOGI << "Export2D: screen fit measured " << j.dump();
}

// ---------------------------------------------------------------------------------------------------------------------
// R17A (07/12/2026): photo test of the ball under the see-through parts (VPX_EXPORT2D_PASSO=foto, list of the points in
// VPX_EXPORT2D_FOTO). For every point it saves four small pictures of the SAME spot, taken with the camera and the size of
// the bake (rows top first, linear HDR as captured):
//   0 «C1» ball, every part drawn        1 «C0» no ball, every part drawn
//   2 «O1» ball, see-through parts hidden   3 «O0» no ball, see-through parts hidden
// The 2D game takes the same four pictures of the same point (PLAY2D_FOTO_PALLINA): the contrast the table leaves to the
// ball is the ratio of the two differences, so the two worlds are compared point by point by the checking tool. Nothing
// here knows a table or a part name (D-029): the points come from the caller, the parts are selected by material opacity.
struct FotoPunto
{
   string nome;
   Vertex3Ds pos;         // ball centre (playfield units)
   float raggi = 1.f;     // R21B: how many ball radii the crop of this point holds (1 = the ball and its rim, as before)
};
static std::vector<FotoPunto> s_fotoPunti;
static std::vector<Light*> s_fotoLuci;
static size_t s_fotoPunto = 0;
static int s_fotoVariante = 0;     // 0..3, see above
static int s_fotoAttesa = 4;       // frames waited after the ball is placed before the photo
static int s_fotoConta = 0;
static bool s_fotoPronta = false;  // the current photo was asked for (capture pending or done)
static bool s_fotoLetto = false;   // the list of points was read
static bool s_fotoFine = false;
static Ball* s_fotoPalla = nullptr;
static std::vector<uint8_t> s_fotoCrop[4]; // the four pictures of the current point (cropped region, linear HDR)
static std::vector<uint8_t> s_fotoSrgb[4]; // R17I: the same four crops in 8 bits sRGB (Tonemap + bloom of the bake)
static bool s_fotoBloomLogged = false;     // the bloom parameters of the photo copies are logged once per run
static int s_fotoX0 = 0, s_fotoY0 = 0, s_fotoW = 0, s_fotoH = 0;
static float s_fotoCx = 0.f, s_fotoCy = 0.f, s_fotoR = 0.f; // centre and radius of the ball on the bake, in baked pixels

// Table point -> baked pixel (the camera of the bake, row vector convention as VPX)
static void FotoPixel(const Vertex3Ds& v, double& px, double& py)
{
   double VP[16];
   for (int i = 0; i < 4; i++)
      for (int j = 0; j < 4; j++)
      {
         VP[i * 4 + j] = 0.0;
         for (int k = 0; k < 4; k++)
            VP[i * 4 + j] += (double)s_view.m[i][k] * (double)s_proj.m[k][j];
      }
   double q[4];
   for (int j = 0; j < 4; j++)
      q[j] = (double)v.x * VP[j] + (double)v.y * VP[4 + j] + (double)v.z * VP[8 + j] + VP[12 + j];
   px = (q[0] / q[3] + 1.0) * 0.5 * (double)s_width;
   py = (1.0 - q[1] / q[3]) * 0.5 * (double)s_height;
}

static void FotoLeggi()
{
   s_fotoLetto = true;
   const char* const f = std::getenv("VPX_EXPORT2D_FOTO");
   if (!f || !*f)
   {
      PLOGE << "Export2D: photo test without VPX_EXPORT2D_FOTO (list of the points), nothing to do";
      s_fotoFine = true;
      return;
   }
   std::ifstream in(f);
   nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
   if (!j.is_object())
   {
      PLOGE << "Export2D: photo test list unreadable (" << f << ")";
      s_fotoFine = true;
      return;
   }
   s_fotoAttesa = std::max(1, j.value("attesa", 4));
   for (const nlohmann::json& p : j.value("punti", nlohmann::json::array()))
   {
      // R21B (08/12/2026, PROOF): how many ball radii the crop of this point holds. 1 = the old behaviour (the ball and its
      // rim, for the contrast measure); > 1 = a wider window, so the halo of a light can be measured ring by ring.
      FotoPunto fp { p.value("nome", string()), Vertex3Ds(p.value("x", 0.f), p.value("y", 0.f), p.value("z", 0.f)) };
      fp.raggi = std::max(p.value("raggi", 1.f), 0.25f);
      s_fotoPunti.push_back(std::move(fp));
   }
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemLight)
         s_fotoLuci.push_back(static_cast<Light*>(part));
   // R17L: the state of the lights is the one of the bake (all out), unless the test switch asks for the old behaviour
   PLOGI << "Export2D: photo test, " << s_fotoPunti.size() << " points, " << s_fotoLuci.size()
         << (std::getenv("VPX_EXPORT2D_FOTO_LUCI") != nullptr ? " lights held at full intensity (TEST SWITCH VPX_EXPORT2D_FOTO_LUCI)"
                                                             : " lights held out, as in the bake of fondo.png");
}

// The four pictures of the current point are collected: the crop is written once per point, with the box of the ball
static void FotoScrivi()
{
   const FotoPunto& pt = s_fotoPunti[s_fotoPunto];
   std::error_code ec;
   std::filesystem::create_directories(s_folder, ec);
   {
      std::ofstream f(s_folder / (pt.nome + ".bin"), std::ios::binary | std::ios::trunc);
      for (int k = 0; k < 4; k++)
         f.write(reinterpret_cast<const char*>(s_fotoCrop[k].data()), (std::streamsize)s_fotoCrop[k].size());
   }
   nlohmann::json j;
   j["nome"] = pt.nome;
   j["pos"] = { pt.pos.x, pt.pos.y, pt.pos.z };
   j["x0"] = s_fotoX0;
   j["y0"] = s_fotoY0;
   j["w"] = s_fotoW;
   j["h"] = s_fotoH;
   j["centro"] = { s_fotoCx, s_fotoCy };
   j["raggio"] = s_fotoR;
   j["varianti"] = { "C1", "C0", "O1", "O0" };
   // R17I: the 8 bit sRGB copies of the four photos, the same Tonemap() and the same bloom of the bake. The checking tool
   // reads these and needs no exposure guess (the numbers are directly comparable with fondo.png of the package).
   nlohmann::json copie = nlohmann::json::array();
   for (int k = 0; k < 4; k++)
   {
      const string nome = pt.nome + (k == 0 ? "_C1" : k == 1 ? "_C0" : k == 2 ? "_O1" : "_O0") + ".png";
      if (!s_fotoSrgb[k].empty() && SavePng(s_folder / nome, s_fotoW, s_fotoH, s_fotoSrgb[k].data()))
         copie.push_back(nome);
      else
         PLOGE << "Export2D: 8 bit copy of photo " << nome << " not written";
   }
   j["copie_srgb"] = copie;
   std::ofstream f(s_folder / (pt.nome + ".json"), std::ios::trunc);
   f << j.dump() << "\n";
}

// R17I (07/12/2026): the same picture in 8 bits sRGB, through the very Tonemap() of the bake (exposure and tonemapper of
// the table plus the picture settings of the final export) and with the same bloom (BloomParams + BloomVPX of the whole
// frame: the bloom is a property of the frame, not of the crop). The checking tool can then compare a photo of the 3D game
// with fondo.png / palla.png of the 2D package without guessing any exposure gain in Python. One buffer per variant, kept
// until the four photos of the point are written (the buffers s_fotoSrgb above).
static void FotoCopiaSrgb()
{
   if (s_fotoW <= 0 || s_fotoH <= 0 || s_sWidth != s_width || s_sHeight != s_height)
      return;
   const size_t N = (size_t)s_width * s_height;
   const bool flipY = bgfx::getCaps()->originBottomLeft;
   std::vector<float> lin(N * 3);
   for (int y = 0; y < s_height; y++)
   {
      const int sy = flipY ? s_height - 1 - y : y; // rows from the top, as the bake reads fondo_colore.bin
      const uint8_t* const row = s_sColorData.data() + (size_t)sy * s_width * 8;
      for (int x = 0; x < s_width; x++)
      {
         const uint16_t* const c = reinterpret_cast<const uint16_t*>(row) + x * 4;
         for (int k = 0; k < 3; k++)
            lin[((size_t)y * s_width + x) * 3 + k] = HalfToFloat(c[k]);
      }
   }
   const BloomPar bp = BloomParams(s_width, s_height, !s_fotoBloomLogged);
   s_fotoBloomLogged = true;
   // R17M (07/12/2026): TEST switch, off by default. VPX_EXPORT2D_FOTO_SENZA_BLOOM=1 keeps the bloom out of the photo, so
   // the light that the post-process adds over the ball can be told apart from the light the ball shader and the parts in
   // front of the ball already carry. It touches the photo copies only (the bake reads the bloom the same way as before).
   static const bool s_fotoSenzaBloom = std::getenv("VPX_EXPORT2D_FOTO_SENZA_BLOOM") != nullptr;
   if (bp.active && s_fotoSenzaBloom)
      PLOGI << "Export2D: photo test without bloom (TEST SWITCH VPX_EXPORT2D_FOTO_SENZA_BLOOM)";
   if (bp.active && !s_fotoSenzaBloom)
   {
      std::vector<float> bloom;
      BloomVPX(lin.data(), s_width, s_height, bp.fpX, bp.fpY, bp.strength, bloom);
      for (size_t i = 0; i < N * 3; i++)
         lin[i] += bloom[i];
   }
   std::vector<uint8_t>& out = s_fotoSrgb[s_fotoVariante];
   out.assign((size_t)s_fotoW * s_fotoH * 4, 255);
   for (int y = 0; y < s_fotoH; y++)
      for (int x = 0; x < s_fotoW; x++)
      {
         const int sx = s_fotoX0 + x, sy = s_fotoY0 + y;
         if (sx < 0 || sx >= s_width || sy < 0 || sy >= s_height)
            continue;
         Tonemap(&lin[((size_t)sy * s_width + sx) * 3], &out[((size_t)y * s_fotoW + x) * 4]);
      }
}

// Reads the crop of the current variant out of the whole-frame readback (called when the readback is ready)
static void OnFotoFrameSubmitted(uint32_t frameIdx)
{
   std::lock_guard lock(s_mutex);
   if (s_sphase != SPhase::Off || s_sReadyFrame == UINT32_MAX || frameIdx < s_sReadyFrame || !s_fotoPronta || s_fotoPunto >= s_fotoPunti.size())
      return;
   if (s_sColorFormat != bgfx::TextureFormat::RGBA16F || s_fotoW <= 0 || s_fotoH <= 0 || s_sWidth != s_width || s_sHeight != s_height)
   {
      PLOGE << "Export2D: photo of point " << s_fotoPunti[s_fotoPunto].nome << " skipped (frame " << s_sWidth << "x" << s_sHeight << " "
            << FormatName(s_sColorFormat) << ")";
   }
   else
   {
      const bool flipY = bgfx::getCaps()->originBottomLeft;
      std::vector<uint8_t>& out = s_fotoCrop[s_fotoVariante];
      out.resize((size_t)s_fotoW * s_fotoH * 8);
      for (int y = 0; y < s_fotoH; y++)
      {
         const int sy = flipY ? s_height - 1 - (s_fotoY0 + y) : (s_fotoY0 + y);
         if (sy < 0 || sy >= s_height)
            continue;
         const uint8_t* const src = s_sColorData.data() + ((size_t)sy * s_width + (size_t)s_fotoX0) * 8;
         memcpy(out.data() + (size_t)y * s_fotoW * 8, src, (size_t)s_fotoW * 8);
      }
   }
   s_sReadyFrame = UINT32_MAX;
   s_fotoPronta = false;
   // R17I: the 8 bit sRGB copy of this same crop, tonemapped as the bake (needs s_fotoVariante = the variant just read)
   FotoCopiaSrgb();
   if (++s_fotoVariante >= 4)
   {
      s_fotoVariante = 0;
      FotoScrivi();
      s_fotoPunto++;
   }
   s_fotoConta = 0;
}

static void FotoFrame()
{
   if (!s_fotoLetto)
      FotoLeggi();
   if (s_fotoFine || g_pplayer == nullptr || s_state != State::Done)
      return; // the camera and the size of the bake are known only after the static prepass
   // R17I: the 8 bit copies are tonemapped with the exposure and the tonemapper of the table, which the bake reads with
   // LoadPictureSettings (BakeFinal): the photo step has to read them too, or the copies would use the defaults.
   static bool s_fotoImpostazioni = false;
   if (!s_fotoImpostazioni)
   {
      s_fotoImpostazioni = true;
      LoadPictureSettings();
   }
   // R17L (07/12/2026): the SAME light state as the bake, not «every light at full intensity». fondo.png is the STATIC
   // prepass picture of the table, and a static frame draws no light at all: Light::Render draws its lightmap only when the
   // frame is not static-only, Flasher::Render is «always dynamic», so neither ends up in the baked background. The 2D game
   // draws that same picture and ADDS the baked light sprites on top of it at the intensity the game has at that moment.
   // With every light at intensity 0 the photo of the 3D game is therefore the very base picture the 2D game shows, the
   // light show cannot move the numbers from one photo to the next (both worlds are in the same state by construction,
   // independently of when each run takes its photo), and the comparison of a point holds the ball and what is in front of
   // it, nothing else. R17J showed why «all at full» is not usable: the bright zones blow to white and the free playfield
   // points came out |C1-C0| = 0 in VPX (nothing left to measure).
   // Test switch, off by default: VPX_EXPORT2D_FOTO_LUCI=1 restores the old «every light at full intensity».
   static const bool s_fotoLuciAccese = std::getenv("VPX_EXPORT2D_FOTO_LUCI") != nullptr;
   for (Light* light : s_fotoLuci)
      light->m_export2DIntensity = s_fotoLuciAccese ? light->m_d.m_intensity * light->m_d.m_intensity_scale : 0.f;
   if (s_fotoPunto >= s_fotoPunti.size())
   {
      s_fotoFine = true;
      s_fotoNascondi = false;
      if (s_fotoPalla)
         s_fotoPalla->m_d.m_visible = false;
      std::error_code ec;
      std::filesystem::create_directories(s_folder, ec);
      nlohmann::json j = { { "punti", (int)s_fotoPunti.size() }, { "larghezza", s_width }, { "altezza", s_height },
                           { "varianti", { "C1", "C0", "O1", "O0" } } };
      std::ofstream f(s_folder / "foto.json", std::ios::trunc);
      f << j.dump(2) << "\n";
      PLOGI << "Export2D: photo test written, " << s_fotoPunti.size() << " points in " << PathToUTF8(s_folder);
      g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   const FotoPunto& pt = s_fotoPunti[s_fotoPunto];
   const bool conPalla = s_fotoVariante == 0 || s_fotoVariante == 2;
   s_fotoNascondi = s_fotoVariante >= 2;
   if (s_fotoPalla == nullptr || std::find(g_pplayer->m_vball.begin(), g_pplayer->m_vball.end(), s_fotoPalla) == g_pplayer->m_vball.end())
      s_fotoPalla = g_pplayer->CreateBall(pt.pos.x, pt.pos.y, pt.pos.z, 0.f, 0.f, 0.f, 25.f, 1.f);
   if (s_fotoPalla)
   {
      s_fotoPalla->SetPosition(pt.pos);
      s_fotoPalla->SetVelocity(vec3(0.f, 0.f, 0.f));
      s_fotoPalla->m_d.m_visible = conPalla;
   }
   // R20D4 (07/12/2026, TEST only, off by default): VPX_EXPORT2D_PROVA_ALONE=<colore> puts the lights that TINGE (visible,
   // bulb light, modulate_vs_add >= 0.5, and moving according to the game registry when it has one) at the given colour, at
   // the intensity of the .vpx, and makes them follow the photo ball (x, y + 15, halo height z + 25) at EVERY frame before
   // the drawing: the table script writes them again, so this is the only way the 3D photo shows the same halo of the proof.
   // Nothing of this runs without the variable.
   if (const char* const alone = std::getenv("VPX_EXPORT2D_PROVA_ALONE"); alone && *alone)
   {
      static const int coloreAlone = std::atoi(alone);
      const char* const virgola = strchr(alone, ',');
      const float intensitaAlone = virgola ? (float)atof(virgola + 1) : 0.f; // R20D5: colour[,intensity]
      LeggiRegistro(); // the moving lights of the game registry, when the bake folder has one
      for (Light* light : s_fotoLuci)
      {
         if (!light->m_d.m_visible || !light->m_d.m_BulbLight || light->m_d.m_modulate_vs_add < 0.5f)
            continue;
         if (const auto itr = s_luciRegistro.find(light->GetName()); itr != s_luciRegistro.end() && !itr->second.mobile)
            continue;
         light->m_d.m_color = light->m_d.m_color2 = (COLORREF)coloreAlone;
         // R20D5: the intensity of the proof is the one given (the one the game has: MIB 12, not the 20 of the .vpx, which
         // saturated the 3D photo), else the one of the .vpx.
         light->m_export2DIntensity = intensitaAlone > 0.f ? intensitaAlone : light->m_d.m_intensity * light->m_d.m_intensity_scale;
         if (s_fotoPalla)
         {
            light->m_d.m_vCenter.x = s_fotoPalla->GetPosition().x;
            light->m_d.m_vCenter.y = s_fotoPalla->GetPosition().y + 15.f;
            light->m_d.m_bulbHaloHeight = s_fotoPalla->GetPosition().z + 25.f;
         }
      }
   }
   // R17B (07/12/2026): only the photo ball may be drawn, so C1-C0 is exactly the
   // ball under test even if the table script has balls of its own.
   for (Ball* b : g_pplayer->m_vball)
      if (b != s_fotoPalla)
         b->m_d.m_visible = false;
   // Crop box: the projection of the whole ball (26 directions on the sphere) plus a margin, so the box holds the ball
   // with its soft edge whichever way the camera looks at it
   if (s_fotoPronta || s_fotoVariante == 0)
   {
      if (s_fotoVariante == 0)
      {
         double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
         for (int a = -1; a <= 1; a++)
            for (int b = -1; b <= 1; b++)
               for (int c = -1; c <= 1; c++)
               {
                  const double l = sqrt((double)(a * a + b * b + c * c));
                  if (l < 0.5)
                     continue;
                  double px, py;
                  const float rr = 25.0f * pt.raggi; // R21B: the ball, times the radii asked for by the proof
                  FotoPixel(Vertex3Ds(pt.pos.x + (float)(a * rr / l), pt.pos.y + (float)(b * rr / l), pt.pos.z + (float)(c * rr / l)), px, py);
                  x0 = std::min(x0, px), x1 = std::max(x1, px);
                  y0 = std::min(y0, py), y1 = std::max(y1, py);
               }
         x0 = std::floor(x0) - 4, y0 = std::floor(y0) - 4, x1 = std::ceil(x1) + 4, y1 = std::ceil(y1) + 4;
         x0 = std::max(0.0, x0), y0 = std::max(0.0, y0), x1 = std::min((double)s_width, x1), y1 = std::min((double)s_height, y1);
         s_fotoX0 = std::clamp((int)x0, 0, std::max(0, s_width - 1));
         s_fotoY0 = std::clamp((int)y0, 0, std::max(0, s_height - 1));
         s_fotoW = std::clamp((int)(x1 - x0), 1, s_width - s_fotoX0);
         s_fotoH = std::clamp((int)(y1 - y0), 1, s_height - s_fotoY0);
         s_fotoCx = (float)((x0 + x1) * 0.5);
         s_fotoCy = (float)((y0 + y1) * 0.5);
         s_fotoR = (float)std::max(x1 - x0, y1 - y0) * 0.5f;
      }
   }
   if (!s_fotoPronta && ++s_fotoConta >= s_fotoAttesa)
   {
      s_fotoConta = 0;
      s_fotoPronta = true;
      s_captureFrame = true; // the readback is taken by AfterDynamics, the crop by OnFotoFrameSubmitted
   }
}

// ---------------------------------------------------------------------------------------------------------------------
// R18E (07/12/2026): WHOLE TABLE photo, in the camera and the size of the bake, with a chosen state of the lights. It is
// the 3D half of strumenti/controlla_tavolo_2d.py: the same picture is taken on the 2D side by Play2D
// (PLAY2D_FOTO_TAVOLO) and every pixel of the two frames is compared, so everything VPX draws has to be in the 2D
// package or be declared. TEST ONLY, off by default (VPX_EXPORT2D_SCHERMO=<file>) and only in its own step
// (VPX_EXPORT2D_PASSO=schermo): no step of the bake touches it and nothing of the bake changes on disk.
// The file is {"attesa": N, "uscita": "<folder>", "stati": [ ... ]}: one picture per state, written as
// <uscita>/<nome>.png (8 bit sRGB, the very Tonemap() and the very bloom of the bake, as the 8 bit copies of the photo
// test of R17I, so the frames are directly comparable with fondo.png and with the window of Play2D):
//   {"nome": "spente",  "luci": 0}   every light out: the state of fondo.png (a static prepass frame draws no light);
//   {"nome": "accese",  "luci": 1}   every light at its OWN full level (m_intensity * m_intensity_scale, the level the
//                                    table gives it and the same one Play2D shows with PLAY2D_TUTTE_ACCESE: not a maximum
//                                    invented here);
//   {"nome": "gioco",   "stato": f}  the light state recorded from a game (the file of PLAY2D_STATO_LUCI, lines
//                                    «foto <n> luce <nome> <intensita> <pieno>»): the SAME instant in both worlds;
//   {"nome": "libere",  "libere": 1} the lights as the running game has them, nothing forced: it is the state to RECORD.
//   {"nome": "x", "una": "<luce>"}   ONE light at its own full level, every other light out (R18F): the state that tells
//                                    a per-light baking error from a superposition error (the bloom of VPX and its
//                                    tonemapper work on the SUM of the lights, so «all on» is not the sum of «one on»).
// No ball is drawn in any state (every ball is hidden), so what is compared is the table and its lights.
struct SchermoStato
{
   string nome;
   float luci = 0.f;   // fraction of the light's own full level (0 = out, 1 = its level)
   string stato;       // recorded state to replay (empty = none)
   string una;         // name of the ONE light to hold at its full level (empty = none, R18F)
   bool libere = false; // leave the lights to the running game
   // R18H (07/12/2026), TEST: numeric fields forced through the property the table script writes, so that a photo shows the
   // very state the pose of the bake was made at (nothing is forced when the list is empty)
   struct Forzatura { string parte, prop; float valore = 0.f; };
   std::vector<Forzatura> forzati;
};
static std::vector<SchermoStato> s_scrStati;
static size_t s_scrStato = 0;
static bool s_scrLetto = false, s_scrPronta = false, s_scrFine = false;
static int s_scrAttesa = 20, s_scrConta = 0;
static std::filesystem::path s_scrOut;
static std::map<string, float> s_scrLuciReg; // recorded intensity per light name (states with "stato")

static void SchermoLeggi()
{
   s_scrLetto = true;
   const char* const f = std::getenv("VPX_EXPORT2D_SCHERMO");
   if (!f || !*f)
   {
      PLOGE << "Export2D: whole table photo step without VPX_EXPORT2D_SCHERMO, nothing to do";
      s_scrFine = true;
      return;
   }
   std::ifstream in(f);
   nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
   if (!j.is_object())
   {
      PLOGE << "Export2D: whole table photo list unreadable (" << f << ")";
      s_scrFine = true;
      return;
   }
   s_scrAttesa = std::max(1, j.value("attesa", 20));
   s_scrOut = j.value("uscita", string());
   for (const nlohmann::json& js : j.value("stati", nlohmann::json::array()))
   {
      SchermoStato st;
      st.nome = js.value("nome", string());
      st.libere = js.value("libere", 0) != 0;
      st.luci = js.value("luci", 0.f);
      st.stato = js.value("stato", string());
      st.una = js.value("una", string());
      if (js.contains("forza") && js["forza"].is_array())
         for (const auto& jf : js["forza"])
         {
            SchermoStato::Forzatura fz;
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
         // Recorded state of a game (file of PLAY2D_STATO_LUCI). One line per light, the current intensity is the third
         // number after the name: «foto <foto> luce <nome> <intensita> <pieno>». Every light not in the file is OFF,
         // which is what the game had (a light the recorder did not see is a light that did not exist there).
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
            s_scrLuciReg[c] = cur;
            lette++;
         }
         PLOGI << "Export2D: whole table photo, recorded light state " << st.stato << ": " << lette << " lights";
      }
      s_scrStati.push_back(st);
   }
   PLOGI << "Export2D: whole table photo (TEST), " << s_scrStati.size() << " states, " << s_scrAttesa << " frames each, folder "
         << PathToUTF8(s_scrOut);
}

// Holds every light of the table at the state of the photo and hides every ball. Called every frame, like FotoFrame does
// for its own step: the light show of the game must not slip into the picture between the state and the capture.
static void SchermoApplica(const SchermoStato& st)
{
   if (g_pplayer == nullptr || g_pplayer->m_ptable == nullptr)
      return;
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
   {
      if (part->GetItemType() != eItemLight)
         continue;
      Light* const light = static_cast<Light*>(part);
      if (st.libere)
      {
         light->m_export2DIntensity = -1.f; // the game's own state, nothing forced
         continue;
      }
      float v = st.luci * light->m_d.m_intensity * light->m_d.m_intensity_scale;
      if (!st.una.empty()) // R18F: this light alone at its full level, the others out (same full as Play2D)
         v = part->GetName() == st.una ? light->m_d.m_intensity * light->m_d.m_intensity_scale : 0.f;
      if (!st.stato.empty())
      {
         const auto it = s_scrLuciReg.find(part->GetName());
         v = it != s_scrLuciReg.end() ? it->second : 0.f;
      }
      light->m_export2DIntensity = v;
   }
   for (Ball* b : g_pplayer->m_vball)
      b->m_d.m_visible = false;
   // R18H (TEST): the numeric fields of the state, forced through the very property the table script writes
   for (const SchermoStato::Forzatura& fz : st.forzati)
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetName() == fz.parte)
            SetFloatProp(part, fz.prop, fz.valore);
}

// The whole frame of the last readback as an 8 bit sRGB PNG: same conversion of FotoCopiaSrgb (bloom of the frame, then
// the Tonemap of the bake), applied to every pixel instead of a crop.
static bool SchermoSrgb(const std::filesystem::path& p)
{
   if (s_width <= 0 || s_height <= 0 || s_sWidth != s_width || s_sHeight != s_height || s_sColorFormat != bgfx::TextureFormat::RGBA16F)
   {
      PLOGE << "Export2D: whole table photo not written (" << s_sWidth << "x" << s_sHeight << " " << FormatName(s_sColorFormat) << ")";
      return false;
   }
   const size_t N = (size_t)s_width * s_height;
   const bool flipY = bgfx::getCaps()->originBottomLeft;
   std::vector<float> lin(N * 3);
   for (int y = 0; y < s_height; y++)
   {
      const int sy = flipY ? s_height - 1 - y : y; // rows from the top, as fondo_colore.bin
      const uint8_t* const row = s_sColorData.data() + (size_t)sy * s_width * 8;
      for (int x = 0; x < s_width; x++)
      {
         const uint16_t* const c = reinterpret_cast<const uint16_t*>(row) + x * 4;
         for (int k = 0; k < 3; k++)
            lin[((size_t)y * s_width + x) * 3 + k] = HalfToFloat(c[k]);
      }
   }
   const BloomPar bp = BloomParams(s_width, s_height, false);
   if (bp.active)
   {
      std::vector<float> bloom;
      BloomVPX(lin.data(), s_width, s_height, bp.fpX, bp.fpY, bp.strength, bloom);
      for (size_t i = 0; i < N * 3; i++)
         lin[i] += bloom[i];
   }
   std::vector<uint8_t> rgba(N * 4, 255);
   for (size_t i = 0; i < N; i++)
      Tonemap(&lin[i * 3], &rgba[i * 4]);
   return SavePng(p, s_width, s_height, rgba.data());
}

static void OnSchermoFrameSubmitted(uint32_t frameIdx)
{
   std::lock_guard lock(s_mutex);
   if (s_sReadyFrame == UINT32_MAX || frameIdx < s_sReadyFrame || !s_scrPronta || s_scrStato >= s_scrStati.size())
      return;
   s_sReadyFrame = UINT32_MAX;
   s_scrPronta = false;
   const SchermoStato& st = s_scrStati[s_scrStato];
   std::error_code ec;
   std::filesystem::create_directories(s_scrOut, ec);
   if (SchermoSrgb(s_scrOut / (st.nome + ".png")))
      PLOGI << "Export2D: whole table photo '" << st.nome << "' written (" << s_width << "x" << s_height << ")";
   else
      PLOGE << "Export2D: whole table photo '" << st.nome << "' NOT written";
   s_scrStato++;
   s_scrConta = 0;
}

static void SchermoFrame()
{
   if (!s_scrLetto)
      SchermoLeggi();
   if (s_scrFine || g_pplayer == nullptr || s_state != State::Done)
      return; // the camera and the size of the bake are known only after the static prepass
   static bool s_scrImpostazioni = false;
   if (!s_scrImpostazioni)
   {
      s_scrImpostazioni = true;
      LoadPictureSettings(); // exposure and tonemapper of the table, as the bake (BakeFinal) does
   }
   if (s_scrStato >= s_scrStati.size())
   {
      s_scrFine = true;
      std::error_code ec;
      std::filesystem::create_directories(s_scrOut, ec);
      nlohmann::json j = { { "larghezza", s_width }, { "altezza", s_height }, { "stati", nlohmann::json::array() } };
      for (const SchermoStato& st : s_scrStati)
         j["stati"].push_back(st.nome);
      std::ofstream f(s_scrOut / "schermo.json", std::ios::trunc);
      f << j.dump(2) << "\n";
      PLOGI << "Export2D: whole table photos done, " << s_scrStati.size() << " states in " << PathToUTF8(s_scrOut);
      g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   SchermoApplica(s_scrStati[s_scrStato]);
   if (!s_scrPronta && ++s_scrConta >= s_scrAttesa)
   {
      s_scrConta = 0;
      s_scrPronta = true;
      s_captureFrame = true; // the readback is taken by AfterDynamics, the PNG by OnSchermoFrameSubmitted
   }
}

// R21M (08/12/2026): the score display source of a table (FlexDMD/UltraDMD advertising their DMD, PinMAME advertising the
// machine display, ...) only exists while the table really plays: it appears when the DMD is shown and disappears when the
// game ends. The end of the bake is too late to ask, so the source is latched here the first time it answers, and the final
// export writes the band at the top of the screen from what was latched. Nothing is invented: no source, no band.
static bool s_dispTrovato = false, s_dispSeg = false;
static int s_dispW = 0, s_dispH = 0;

static void AnnotaDisplay(); // R21M: writes display.json in the work folder (the two export runs are separate processes)

// R21M (08/12/2026) DIAGNOSIS, only with VPX_EXPORT2D_DIAG set: one line every 60 calls (at most 10), so a bake says whether
// the probe runs at all and what the display sources look like from here (the default dot matrix link, the link without
// dmd_only filter, and the segment link).
static void DiagDisplay()
{
   static const bool attiva = std::getenv("VPX_EXPORT2D_DIAG") != nullptr;
   static long chiamate = 0, righe = 0;
   if (!attiva)
      return;
   chiamate++;
   if ((chiamate % 60) != 0 || righe >= 10)
      return;
   righe++;
   auto& res = g_pplayer->m_resURIResolver;
   const PinballPlugin::ResURIResolver::DisplayState a = res.GetDisplayState(PinballPlugin::ResURIResolver::DefaultDmdUri);
   const PinballPlugin::ResURIResolver::DisplayState b = res.GetDisplayState("ctrl://default/display");
   const PinballPlugin::ResURIResolver::SegDisplayState c = res.GetSegDisplayState("ctrl://default/seg");
   PLOGI << "Export2D DIAG display #" << chiamate << " dmd_only src " << (a.source != nullptr ? "yes" : "no") << " frame " << (a.state.frame != nullptr ? "yes" : "no")
         << " | display src " << (b.source != nullptr ? "yes" : "no") << " frame " << (b.state.frame != nullptr ? "yes" : "no") << " | seg src "
         << (c.source != nullptr ? "yes" : "no") << " frame " << (c.state.frame != nullptr ? "yes" : "no") << " | sources: " << res.DumpDisplaySources();
}

void SondaDisplay()
{
   if (!g_pplayer || s_dispTrovato)
      return;
   DiagDisplay();
   auto& res = g_pplayer->m_resURIResolver;
   const PinballPlugin::ResURIResolver::DisplayState dmd = res.GetDisplayState(PinballPlugin::ResURIResolver::DefaultDmdUri);
   if (dmd.state.frame != nullptr && dmd.source != nullptr && dmd.source->width > 0 && dmd.source->height > 0)
   {
      s_dispTrovato = true;
      s_dispSeg = false;
      s_dispW = (int)dmd.source->width;
      s_dispH = (int)dmd.source->height;
      PLOGI << "Export2D: score display found while playing: DOT MATRIX DMD " << s_dispW << 'x' << s_dispH << " (default display source of the table)"
            << ", sources seen by VPX: " << res.DumpDisplaySources();
      AnnotaDisplay();
      return;
   }
   const PinballPlugin::ResURIResolver::SegDisplayState seg = res.GetSegDisplayState("ctrl://default/seg");
   if (seg.state.frame != nullptr && seg.source != nullptr && seg.source->nElements > 0)
   {
      s_dispTrovato = true;
      s_dispSeg = true;
      s_dispW = (int)seg.source->nElements * 24; // one segment shape is 24x32 texels
      s_dispH = 32;
      PLOGI << "Export2D: score display found while playing: SEGMENT display, " << seg.source->nElements << " elements (" << s_dispW << 'x' << s_dispH
            << "), sources seen by VPX: " << res.DumpDisplaySources();
      AnnotaDisplay();
   }
}

// R21M: the measure is also written in the work folder (display.json) because the bake of the assets and the final export
// are two separate runs: the run that plays the table sees the display, the final one (which only poses the parts from the
// game registry) may not. It is a measurement, not a setting: without it the export simply writes no band.
static void AnnotaDisplay()
{
   const char* const env = std::getenv("VPX_EXPORT2D");
   if (env == nullptr || env[0] == '\0')
      return;
   std::error_code ec;
   const std::filesystem::path dir { std::string(env) };
   std::filesystem::create_directories(dir, ec);
   std::ofstream f(dir / "display.json", std::ios::trunc);
   f << s_dispW << ' ' << s_dispH << ' ' << (s_dispSeg ? 1 : 0) << '\n';
   if (f)
      PLOGI << "Export2D: score display measured in " << PathToUTF8(dir / "display.json") << " for the final export";
}

bool DisplayTrovato(int& w, int& h, bool& seg)
{
   w = s_dispW;
   h = s_dispH;
   seg = s_dispSeg;
   return s_dispTrovato;
}

void BeforeRender()
{
   if (s_enabled != 1)
      return;
   // R21M (08/12/2026): latch the score display of the table the first time it answers while the table plays
   SondaDisplay();
   // R18G (07/12/2026): TEST step «registra», off by default. It is the recorder only (renderer/RegistroGioco.cpp, driven
   // from Player::PrepareFrame): no bake job is built, nothing of the baking runs or is written, the game keeps running.
   if (s_passo == "registra")
      return;
   if (s_passo == "misura")
   {
      static bool done = false;
      if (!done && g_pplayer)
      {
         done = true;
         Measure();
         g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      }
      return;
   }
   if (s_passo == "foto")
   {
      FotoFrame();
      return;
   }
   if (s_passo == "schermo")
   {
      SchermoFrame();
      return;
   }
   std::lock_guard lock(s_mutex);
   s_bgApplied = false; // flat background of the frame (R16Z): decided here, applied by SkipPart before the parts
   if (s_sphase == SPhase::Build)
   {
      BuildJobs();
      s_sphase = SPhase::Ready;
   }
   s_bgKind = s_jobIdx < s_jobs.size() ? s_jobs[s_jobIdx].bg : 0;
   if (s_sphase == SPhase::Ready)
   {
      if (s_jobIdx >= s_jobs.size())
      {
         s_sphase = SPhase::Done;
         FinishSprites();
         return;
      }
      const SpriteJob& job = s_jobs[s_jobIdx];
      SpriteGroup& grp = s_groups[job.group];
      s_forceDepth = (job.kind == "riposo" && job.step == 1) || job.kind == "trasparente";
      if (job.step == 0 && (job.kind == "flipper" || IsMover(job.kind)))
         ResolveGroup(grp);
      if (job.kind == "palla")
      {
         if (!s_bakeBall)
            s_bakeBall = g_pplayer->CreateBall(s_ballPos[job.step].x, s_ballPos[job.step].y, s_ballPos[job.step].z, 0.f, 0.f, 0.f, 25.f, 1.f);
         grp.drawn = { s_bakeBall };
      }
      if (job.kind == "riposo")
      {
         // Every part except balls, flippers with their decorations, lights and flashers (drawn live or baked apart)
         auto withSprites = [](const IEditable* p) { const ItemTypeEnum t = p->GetItemType(); return t == eItemFlipper || t == eItemSpinner || t == eItemGate; };
         for (SpriteGroup& other : s_groups)
            if (withSprites(other.part))
               ResolveGroup(other);
         grp.drawn.clear();
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
         {
            const ItemTypeEnum t = part->GetItemType();
            if (t == eItemBall || t == eItemFlipper || t == eItemLight || t == eItemFlasher)
               continue;
            if ((t == eItemBumper || t == eItemHitTarget || t == eItemPlunger || t == eItemTrigger) && s_stateRest.count(part))
               continue; // drawn by state
            if (const ScriptPart* sp = ScriptPartOf(part); sp && (sp->visible || sp->dropped || !sp->moved.empty() || !sp->images.empty()))
               continue; // shown / hidden / moved / image changed by the script: its own images
            if (ParteDelRegistro(part))
            {
               LogToltaDalFondo(part);
               continue; // R18H: the poses of the game registry are its only picture (the rest layer would be a double image)
            }
            bool linked = false;
            for (size_t i = 0; i < s_primitives.size(); i++)
               if (s_primitives[i] == part && i < s_everMoved.size() && s_everMoved[i])
                  linked = true; // moving primitive: never frozen in the rest layer
            for (const SpriteGroup& other : s_groups)
               if (withSprites(other.part) && (other.part == part || std::find(other.drawn.begin(), other.drawn.end(), part) != other.drawn.end()))
                  linked = true; // has its own images (or moves with a part that has them)
            if (!linked)
               grp.drawn.push_back(part);
         }
         PLOGI << "Export2D: rest layer with " << grp.drawn.size() << " parts";
      }
      if (IsState(job.kind) || IsScriptKind(job.kind))
         grp.drawn = { job.part };
      if (job.kind == "trasparente")
      {
         // Only a part frozen in the rest layer (a moving or script part has its own images): otherwise nothing to draw
         const std::vector<IEditable*>* const rest = s_restGroup >= 0 ? &s_groups[s_restGroup].drawn : nullptr;
         grp.drawn.clear();
         if (rest && std::find(rest->begin(), rest->end(), job.part) != rest->end())
            grp.drawn = { job.part };
      }
      if (job.kind == "luce" || job.kind == "luce_rif")
      {
         grp.drawn.clear();
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
         {
            const ItemTypeEnum t = part->GetItemType();
            if (t == eItemBall || t == eItemFlasher || (t == eItemLight && (job.kind == "luce_rif" || part != job.part)))
               continue;
            grp.drawn.push_back(part);
         }
      }
      else if (job.kind == "luce_rif_p")
      {
         // Reference of the PAIR (only with VPX_EXPORT2D_COPPIE=1): exactly the scene of «luce_rif», every light off and
         // no flasher, so the difference of the light is light only
         grp.drawn.clear();
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
         {
            const ItemTypeEnum t = part->GetItemType();
            if (t == eItemBall || t == eItemFlasher || t == eItemLight)
               continue;
            grp.drawn.push_back(part);
         }
      }
      else if (job.kind == "flasher")
      {
         // Flasher of R16J (only with VPX_EXPORT2D_FLASHER=1): every light off and only the flasher being baked drawn, so
         // the capture is the reference scene plus that flasher (R16J, 2026-12-06)
         grp.drawn.clear();
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
         {
            const ItemTypeEnum t = part->GetItemType();
            if (t == eItemBall || t == eItemLight || (t == eItemFlasher && part != job.part))
               continue;
            grp.drawn.push_back(part);
         }
      }
      ForzaDinamica(job.part); // R21K: a part with «Static Rendering» must be drawn in its own job frame (see ForzaDinamica)
      s_onlyPart = job.part;
      s_drawn = job.step < 0 ? std::vector<IEditable*> { job.part } : grp.drawn;
      if (job.kind == "riposo" && job.step == 2)
         // Opaque top: without the see-through parts (VPX draws most of them with depth writing on, so a normal
         // capture would put them in the opaque depth too; measured on the pilot table, 2026-12-03)
         s_drawn.erase(std::remove_if(s_drawn.begin(), s_drawn.end(), [](IEditable* p) { return PartOpacity(p) < 0.999f; }), s_drawn.end());
      ApplyJobState(job);
      s_waitFrames = job.step < 0 ? WAIT_PROBE : WAIT_FRAMES;
      s_sphase = SPhase::Capturing;
   }
   else if (s_sphase == SPhase::Capturing && s_sReadyFrame == UINT32_MAX && !s_captureFrame)
   {
      const SpriteJob& job = s_jobs[s_jobIdx];
      TrackMovingPrimitives();
      ApplyJobState(job);
      if (--s_waitFrames > 0)
         return;
      if (job.step < 0)
      {
         s_groups[job.group].probes.push_back(SnapshotPrimitives());
         s_jobIdx++;
         s_sphase = SPhase::Ready;
      }
      else if (s_drawn.empty())
      {
         s_jobIdx++; // Nothing to draw (invisible flipper without decorations)
         s_sphase = SPhase::Ready;
      }
      else
         s_captureFrame = true;
   }
   else if (s_sphase == SPhase::Capturing)
      ApplyJobState(s_jobs[s_jobIdx]);
}

void AfterDynamics(RenderDevice* rd, RenderTarget* rt)
{
   if (s_enabled != 1 || !s_captureFrame)
      return;
   s_captureFrame = false;
   {
      std::lock_guard lock(s_mutex);
      s_sReadyFrame = UINT32_MAX - 1; // readback pending (set to the ready frame by the end of frame command)
      s_captureBgOk = s_bgApplied;    // whether the flat background of the see-through measurement was in this frame (R16Z)
   }
   rd->AddEndOfFrameCmd([rd, rt]()
      {
         const uint16_t w = (uint16_t)rt->GetWidth(), h = (uint16_t)rt->GetHeight();
         if (!bgfx::isValid(s_sColorTex))
         {
            s_sWidth = w;
            s_sHeight = h;
            s_sColorFormat = rt->GetCoreColorFormat();
            s_sDepthFormat = rt->GetCoreDepthFormat();
            s_sColorTex = bgfx::createTexture2D(w, h, false, 1, s_sColorFormat, BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);
            s_sDepthTex = bgfx::createTexture2D(w, h, false, 1, s_sDepthFormat, BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);
            s_sColorData.resize((size_t)w * h * BytesPerPixel(s_sColorFormat));
            s_sDepthData.resize((size_t)w * h * BytesPerPixel(s_sDepthFormat));
            PLOGI << "Export2D: sprite readback " << w << "x" << h << " color " << FormatName(s_sColorFormat) << " depth " << FormatName(s_sDepthFormat);
         }
         rd->NextView();
         auto region = [w, h](bgfx::TextureHandle t)
         {
            bgfx::TextureRegion r;
            r.init(t, 0, 0, w, h);
            r.mip = 0;
            r.z = 0;
            r.depth = 1;
            return r;
         };
         bgfx::blit(rd->m_activeViewId, region(s_sColorTex), region(rt->GetCoreColorTexture()));
         bgfx::blit(rd->m_activeViewId, region(s_sDepthTex), region(rt->GetCoreDepthTexture()));
         const uint32_t f1 = bgfx::read(region(s_sColorTex), s_sColorData.data());
         const uint32_t f2 = bgfx::read(region(s_sDepthTex), s_sDepthData.data());
         std::lock_guard lock(s_mutex);
         s_sReadyFrame = std::max(f1, f2);
      });
}

// Transmission of the see-through part of the current (white) job, measured from its two captures (R16Z, 06/12/2026).
// For every pixel the part covers: T = mean over the 3 channels of (white - black) / (background white - background
// black). The two background values are the MEDIAN of the mean of the 3 channels over the pixels the part does not
// cover, taken from the captures themselves: whatever the renderer wrote there (tonemap, bloom, exposure) cancels out.
// Anything the part adds that does not depend on the background (its own lighting, reflections, light from below)
// cancels out in the difference too. Written as uint16 (0..65535 = T 0..1) in sprite/pezzi/trasparenza_T_<step>.bin,
// rows as the captured colour; pixels the part does not cover get 65535 (no attenuation). Returns false, without
// leaving a file, when the measurement cannot be trusted: the bake then falls back to the material opacity.
static bool WriteTransmission(const SpriteJob& job, const int w, const int h)
{
   const string file = "sprite/pezzi/trasparenza_T_" + std::to_string(job.step) + ".bin"s;
   std::error_code ec;
   const size_t n = (size_t)w * h;
   const string ripiego = "', the material opacity (1 - opacity) is used instead";
   if (!s_captureBgOk || !s_blackBgOk || s_blackStep != job.step || s_blackCapture.size() != s_sColorData.size() || s_blackDepth.size() != s_sDepthData.size()
       || s_prepassDepth.size() != n)
   {
      PLOGE << "Export2D: FALLBACK, transmission of see-through part '" << job.name << "' not measured (flat background or captures missing)" << ripiego;
      std::filesystem::remove(s_folder / file, ec);
      return false;
   }
   // Background black / white: median of the mean of the 3 channels over the pixels the part does not cover (sampled)
   const size_t passo = std::max<size_t>(1, n / 65536);
   auto fondo = [&](const std::vector<uint8_t>& buf)
   {
      std::vector<float> v;
      v.reserve(std::min<size_t>(65536, n));
      for (size_t i = 0; i < n; i += passo)
      {
         if (DepthValue(s_blackDepth.data(), s_sDepthFormat, i) < s_prepassDepth[i] - 1e-6f)
            continue; // pixel the part covers
         const uint16_t* const c = reinterpret_cast<const uint16_t*>(buf.data() + i * 8);
         v.push_back((HalfToFloat(c[0]) + HalfToFloat(c[1]) + HalfToFloat(c[2])) / 3.f);
      }
      if (v.empty())
         return -1.f;
      std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      return v[v.size() / 2];
   };
   const float bgNero = fondo(s_blackCapture), bgBianco = fondo(s_sColorData);
   if (bgNero < 0.f || bgBianco < 0.f || bgBianco - bgNero < 0.05f)
   {
      PLOGE << "Export2D: FALLBACK, transmission of see-through part '" << job.name << "' not measured (background black " << bgNero << ", white " << bgBianco << ripiego;
      std::filesystem::remove(s_folder / file, ec);
      return false;
   }
   std::vector<uint8_t> out(n * 2);
   uint16_t* const t = reinterpret_cast<uint16_t*>(out.data());
   int pixel = 0;
   float tmin = 1.f, tmax = 0.f;
   double tsum = 0.0;
   for (size_t i = 0; i < n; i++)
   {
      t[i] = 65535; // not covered: no attenuation
      const float d = DepthValue(s_blackDepth.data(), s_sDepthFormat, i);
      if (!(d < s_prepassDepth[i] - 1e-6f))
         continue;
      const uint16_t* const cn = reinterpret_cast<const uint16_t*>(s_blackCapture.data() + i * 8);
      const uint16_t* const cb = reinterpret_cast<const uint16_t*>(s_sColorData.data() + i * 8);
      float somma = 0.f;
      for (int k = 0; k < 3; k++)
         somma += (HalfToFloat(cb[k]) - HalfToFloat(cn[k])) / (bgBianco - bgNero);
      const float ti = std::clamp(somma / 3.f, 0.f, 1.f);
      t[i] = (uint16_t)std::lround(ti * 65535.f);
      tmin = std::min(tmin, ti);
      tmax = std::max(tmax, ti);
      tsum += ti;
      pixel++;
   }
   if (pixel == 0)
   {
      PLOGE << "Export2D: FALLBACK, transmission of see-through part '" << job.name << "' not measured (no pixel covered)" << ripiego;
      std::filesystem::remove(s_folder / file, ec);
      return false;
   }
   WriteRaw(s_folder / file, out);
   PLOGI << "Export2D: see-through part '" << job.name << "' transmission MEASURED on " << pixel << " pixels, background black " << bgNero << " white " << bgBianco
         << ", T min " << tmin << " mean " << (float)(tsum / pixel) << " max " << tmax;
   return true;
}

// R21A (08/12/2026): the DEPTH of ONE POSE of a part the game registry moves, on the rectangle of its own image.
// A posed part is kept out of the static prepass (its poses are its only picture), so it is missing from distanza.bin and
// the 2D game would draw the ball over it as if nothing were in front of it (owner's defect: the ball of the crocodile
// kicker drawn on top of the ramp). The distance of the pose is taken from the very depth buffer of the frame that draws
// the pose, and kept as uint16 relative to «base» (VPU 1/4 per step, 0 = the pose does not cover that pixel): the same
// quantity distanza.bin holds, a quarter of a table unit, far finer than the ball (radius 25). Nothing here knows a table
// or a part name (D-029): the poses are the ones of the registry, the rectangle is the one of the image.
static constexpr double POSE_DEPTH_SCALA = 0.25;
static bool s_poseCamOk = false;
static double s_poseInv[16], s_poseCam[3];
static int s_poseGl = -1; // -1 = not known yet, 0 = depth already in [0,1], 1 = depth in [-1,1] (OpenGL)

static bool PoseUnproject(const int x, const int y, const float depth, const int W, const int H, const bool gl, double* out)
{
   const double z = gl ? (double)depth * 2.0 - 1.0 : (double)depth;
   const double X = ((double)x + 0.5) / (double)W * 2.0 - 1.0, Y = 1.0 - ((double)y + 0.5) / (double)H * 2.0;
   double q[4];
   for (int j = 0; j < 4; j++)
      q[j] = X * s_poseInv[j] + Y * s_poseInv[4 + j] + z * s_poseInv[8 + j] + s_poseInv[12 + j];
   if (fabs(q[3]) < 1e-12)
      return false;
   for (int k = 0; k < 3; k++)
      out[k] = q[k] / q[3];
   return true;
}

// Camera of the bake (inverse of view * projection and eye position): computed once, the same numbers of BakeFinal
static void PoseCamera()
{
   if (s_poseCamOk)
      return;
   s_poseCamOk = true;
   double V[16], P[16], VP[16], invV[16];
   for (int k = 0; k < 16; k++)
   {
      V[k] = (double)s_view.m[k / 4][k % 4];
      P[k] = (double)s_proj.m[k / 4][k % 4];
   }
   for (int i = 0; i < 4; i++)
      for (int j = 0; j < 4; j++)
      {
         VP[i * 4 + j] = 0.0;
         for (int k = 0; k < 4; k++)
            VP[i * 4 + j] += V[i * 4 + k] * P[k * 4 + j];
      }
   if (!Invert4(VP, s_poseInv) || !Invert4(V, invV))
   {
      PLOGE << "Export2D: camera matrices not invertible, no depth of the poses";
      s_poseInv[0] = 0.0; // marks the failure
      return;
   }
   // Eye position: where the rays of the pixels meet (least squares), exactly as BakeFinal does (the cabinet view uses an
   // off axis projection, whose eye is not the view matrix translation)
   double A[9] = {}, bb[3] = {};
   for (const auto& [px, py] : { std::pair { 0, 0 }, { s_width - 1, 0 }, { 0, s_height - 1 }, { s_width - 1, s_height - 1 }, { s_width / 2, s_height / 2 } })
   {
      double n[3], f[3];
      if (!PoseUnproject(px, py, s_poseGl == 1 ? 0.f : 0.f, s_width, s_height, s_poseGl == 1, n))
         continue;
      if (!PoseUnproject(px, py, 0.5f, s_width, s_height, s_poseGl == 1, f))
         continue;
      const double l = sqrt((f[0] - n[0]) * (f[0] - n[0]) + (f[1] - n[1]) * (f[1] - n[1]) + (f[2] - n[2]) * (f[2] - n[2]));
      if (l <= 0.0)
         continue;
      const double u[3] = { (f[0] - n[0]) / l, (f[1] - n[1]) / l, (f[2] - n[2]) / l };
      for (int r = 0; r < 3; r++)
         for (int c = 0; c < 3; c++)
         {
            const double m = (r == c ? 1.0 : 0.0) - u[r] * u[c];
            A[r * 3 + c] += m;
            bb[r] += m * n[c];
         }
   }
   const double det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
   if (fabs(det) < 1e-12)
   {
      PLOGE << "Export2D: eye position of the bake not solvable, no depth of the poses";
      s_poseInv[0] = 0.0;
      return;
   }
   for (int k = 0; k < 3; k++)
   {
      double M[9];
      std::copy(A, A + 9, M);
      for (int r = 0; r < 3; r++)
         M[r * 3 + k] = bb[r];
      s_poseCam[k] = (M[0] * (M[4] * M[8] - M[5] * M[7]) - M[1] * (M[3] * M[8] - M[5] * M[6]) + M[2] * (M[3] * M[7] - M[4] * M[6])) / det;
   }
   PLOGI << "Export2D: eye of the poses " << s_poseCam[0] << ' ' << s_poseCam[1] << ' ' << s_poseCam[2];
}

// Writes the depth of the pose on the rectangle (x0, y0, cw, ch) of its image and returns the field for play2d.json
static nlohmann::json WritePoseDepth(const SpriteJob& job, const int w, const int h, const int x0, const int y0, const int cw, const int ch,
                                     const std::vector<uint8_t>& mask)
{
   nlohmann::json out;
   if (s_sDepthFormat != bgfx::TextureFormat::D32F || cw <= 0 || ch <= 0)
   {
      PLOGE << "Export2D: depth of pose " << job.posaRegistro << " of '" << job.name << "' in " << FormatName(s_sDepthFormat) << ", skipped";
      return out;
   }
   // Depth convention of the readback (as BakeFinal: the one putting the surface near the playfield at z ~ 0)
   if (s_poseGl < 0)
   {
      for (int y = y0; y < y0 + ch && s_poseGl < 0; y++)
         for (int x = x0; x < x0 + cw; x++)
         {
            const size_t i = (size_t)y * w + x;
            const float dv = DepthValue(s_sDepthData.data(), s_sDepthFormat, i);
            if (!mask[i] || !(dv > 0.f) || dv > 0.999999f)
               continue;
            const double X = ((double)x + 0.5) / (double)w * 2.0 - 1.0, Y = 1.0 - ((double)y + 0.5) / (double)h * 2.0;
            double q[4];
            auto zAt = [&](double z) { for (int j = 0; j < 4; j++) q[j] = X * s_poseInv[j] + Y * s_poseInv[4 + j] + z * s_poseInv[8 + j] + s_poseInv[12 + j]; return fabs(q[2] / q[3]); };
            s_poseGl = zAt((double)dv * 2.0 - 1.0) < zAt((double)dv) ? 1 : 0;
            break;
         }
      if (s_poseGl < 0)
         return out; // no usable depth sample in this rectangle
      PoseCamera(); // the eye needs to know the convention
   }
   PoseCamera();
   if (s_poseInv[0] == 0.0)
      return out;
   std::vector<uint16_t> rel((size_t)cw * ch, 0);
   std::vector<double> distv((size_t)cw * ch, -1.0);
   double base = -1e30;
   int coperti = 0;
   for (int y = 0; y < ch; y++)
      for (int x = 0; x < cw; x++)
      {
         const size_t si = (size_t)(y0 + y) * w + (x0 + x);
         if (!mask[si])
            continue;
         const float dv = DepthValue(s_sDepthData.data(), s_sDepthFormat, si);
         if (!(dv > 0.f) || dv > 0.999999f)
            continue;
         double p[3];
         if (!PoseUnproject(x0 + x, y0 + y, dv, w, h, s_poseGl == 1, p))
            continue;
         const double d[3] = { p[0] - s_poseCam[0], p[1] - s_poseCam[1], p[2] - s_poseCam[2] };
         const double dist = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
         if (!(dist > 0.0))
            continue;
         distv[(size_t)y * cw + x] = dist;
         base = std::max(base, dist);
         coperti++;
      }
   if (coperti == 0 || base <= -1e29)
      return out;
   // The value relative to base (base = farthest covered pixel + 1, so every value is positive and 0 means «not covered»)
   base += 1.0;
   for (size_t i = 0; i < distv.size(); i++)
   {
      if (distv[i] < 0.0)
         continue;
      const double v = (base - distv[i]) / POSE_DEPTH_SCALA;
      rel[i] = v <= 0.0 ? 1 : (uint16_t)std::min(65535.0, v);
   }
   const string file = "sprite/pezzi/pose_prof_" + job.name + "_" + std::to_string(job.posaRegistro) + ".bin";
   WriteRaw(s_folder / file, std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(rel.data()), reinterpret_cast<const uint8_t*>(rel.data()) + rel.size() * 2));
   out = { { "file", file }, { "w", cw }, { "h", ch }, { "base", base }, { "scala", POSE_DEPTH_SCALA }, { "opacita", PartOpacity(job.part) } };
   PLOGI << "Export2D: depth of pose " << job.posaRegistro << " of '" << job.name << "' written (" << cw << 'x' << ch << ", " << coperti << " pixels covered, base "
         << base << ", opacity " << PartOpacity(job.part) << ")";
   return out;
}

// Returns false (and writes nothing) when the image is empty and allowEmpty is false
static bool SaveSprite(const SpriteJob& job, bool allowEmpty)
{
   const int w = s_sWidth, h = s_sHeight;
   if (w != s_width || h != s_height || s_sColorFormat != bgfx::TextureFormat::RGBA16F)
   {
      PLOGE << "Export2D: sprite buffer " << w << "x" << h << " " << FormatName(s_sColorFormat) << " does not match the static prepass, skipped";
      return true;
   }
   if (job.kind == "luce_rif")
   {
      // Reference for the lights: whole screen, RGBA16F, rows as fondo_colore.bin
      s_lightRef = s_sColorData;
      const string file = "sprite/luci/luci_spente.bin";
      WriteRaw(s_folder / file, s_sColorData);
      std::ostringstream e;
      e << (s_spritesWritten["luci"]++ ? ",\n" : "") << "    {\"nome\": \"luci_spente\", \"tipo\": \"luce_rif\", \"passo\": 0, \"valore\": 0, \"x\": 0, \"y\": 0, \"w\": " << w
        << ", \"h\": " << h << ", \"file\": \"" << file << "\"}";
      s_spritesJson["luci"] += e.str();
      return true;
   }
   if (job.kind == "luce_rif_p")
   {
      // Reference of the PAIR (R16J3): no file and no sprite entry, it is used only by the part of the job right after this
      s_pairRef = s_sColorData;
      s_pairValid = true;
      return true;
   }
   if (job.kind == "riposo" && job.step == 1)
   {
      // Depth of the table with the parts at rest (D32F, whole screen, rows as fondo_profondita.bin)
      if (s_sDepthFormat != bgfx::TextureFormat::D32F)
      {
         PLOGE << "Export2D: depth of the parts at rest in " << FormatName(s_sDepthFormat) << ", skipped";
         return true;
      }
      const string file = "sprite/pezzi/riposo_profondita.bin";
      WriteRaw(s_folder / file, s_sDepthData);
      std::ostringstream e;
      e << (s_spritesWritten["pezzi"]++ ? ",\n" : "") << "    {\"nome\": \"riposo\", \"tipo\": \"riposo_prof\", \"passo\": 1, \"valore\": 0, \"x\": 0, \"y\": 0, \"w\": " << w
        << ", \"h\": " << h << ", \"file\": \"" << file << "\", \"byte_pixel\": 4}";
      s_spritesJson["pezzi"] += e.str();
      return true;
   }
   if ((job.kind == "riposo" && job.step == 2) || job.kind == "trasparente")
   {
      // Transparency map inputs (D32F, whole screen, rows as fondo_profondita.bin): the opaque top of the rest layer, and
      // each see-through part alone. R16Z (06/12/2026): a see-through part is captured over a black background and then
      // over a white one, so that its real transmission is measured (WriteTransmission) instead of guessed from the
      // material opacity. Its depth is written with the black frame and carries the name of the measured file.
      if (s_sDepthFormat != bgfx::TextureFormat::D32F)
      {
         PLOGE << "Export2D: depth for the transparency map in " << FormatName(s_sDepthFormat) << ", skipped";
         return true;
      }
      const bool opaque = job.kind == "riposo";
      if (!opaque)
      {
         if (job.bg == 2)
         {
            WriteTransmission(job, w, h); // white frame: only the transmission is used, no sprite entry of its own
            return true;
         }
         s_blackCapture = s_sColorData; // black frame: held for the white one
         s_blackDepth = s_sDepthData;
         s_blackStep = job.step;
         s_blackBgOk = s_captureBgOk;
      }
      const string file = opaque ? "sprite/pezzi/riposo_profondita_opaca.bin"s : "sprite/pezzi/trasparente_" + std::to_string(job.step) + ".bin";
      WriteRaw(s_folder / file, s_sDepthData);
      // R17B (07/12/2026): the same capture is the table WITHOUT the see-through parts
      // (T in the director's formula). Save its raw HDR colour; BakeFinal applies the
      // SAME bloom and tonemap of fondo.png before computing C0s - Ts.
      if (opaque && s_sColorFormat == bgfx::TextureFormat::RGBA16F && s_sColorData.size() == (size_t)w * h * 8)
      {
         std::vector<uint8_t> rawTop((size_t)w * h * 8);
         const bool bottom = bgfx::getCaps()->originBottomLeft;
         for (int y = 0; y < h; y++)
         {
            const int sy = bottom ? h - 1 - y : y;
            memcpy(rawTop.data() + (size_t)y * w * 8, s_sColorData.data() + (size_t)sy * w * 8, (size_t)w * 8);
         }
         WriteRaw(s_folder / "tavolo_senza_veli_colore.bin", rawTop);
      }
      std::ostringstream e;
      e << (s_spritesWritten["pezzi"]++ ? ",\n" : "") << "    {\"nome\": " << nlohmann::json(opaque ? "riposo"s : job.name).dump() << ", \"tipo\": \""
        << (opaque ? "riposo_prof_opaca" : "trasparente_prof") << "\", \"passo\": " << job.step << ", \"valore\": " << job.value
        << ", \"x\": 0, \"y\": 0, \"w\": " << w << ", \"h\": " << h << ", \"file\": \"" << file << "\", \"byte_pixel\": 4";
      if (!opaque)
      {
         // "pallina": 1 = the part veils the ball with its measured T (R17B, 07/12/2026): VPX draws the opaque ball first
         // and blends every transparent part over it, so the ball factor and the veil on the table are the same measured T.
         const bool nasconde = PartHidesBall(job.part);
         e << ", \"trasmissione\": \"sprite/pezzi/trasparenza_T_" << job.step << ".bin\", \"pallina\": " << (nasconde ? 1 : 0);
         PLOGI << "Export2D: see-through part '" << job.name << "' (material opacity active): "
               << (nasconde ? "it veils the ball, ball factor = measured T" : "the ball is drawn over it, ball factor 1") << ", veil T measured";
      }
      e << "}";
      s_spritesJson["pezzi"] += e.str();
      return true;
   }
   const int band = g_pplayer ?(int)((float)h * RenderView::GetPlayfieldTopBand(g_pplayer->m_ptable) + 0.5f) : 0;
   // The difference uses the reference of the PAIR only when the pairs are on (VPX_EXPORT2D_COPPIE=1, off by default) and
   // when the reference was captured right before this part; otherwise the single reference of the beginning of the bake
   const bool coppia = CoppieAccese() && (job.kind == "luce" || job.kind == "flasher") && s_pairValid && s_pairRef.size() == s_sColorData.size();
   const bool flipY = bgfx::getCaps()->originBottomLeft;
   // Pixels of the part = in front of the static prepass
   int x0 = w, y0 = h, x1 = -1, y1 = -1;
   std::vector<uint8_t> mask((size_t)w * h, 0);
   for (int y = 0; y < h; y++)
   {
      const int screenY = flipY ? h - 1 - y : y;
      if (screenY < band)
         continue;
      for (int x = 0; x < w; x++)
      {
         const size_t i = (size_t)y * w + x;
         bool inPart;
         if (job.kind == "riposo" || IsScriptKind(job.kind) || IsRegistroKind(job.kind))
         {
            // Moving parts at rest: in front of the static table, or changing its color (transparent parts)
            const uint16_t* const a = reinterpret_cast<const uint16_t*>(s_sColorData.data() + i * 8);
            const uint16_t* const b = reinterpret_cast<const uint16_t*>(s_colorData.data() + i * 8);
            float d = 0.f;
            for (int k = 0; k < 3; k++)
               d = std::max(d, fabsf(HalfToFloat(a[k]) - HalfToFloat(b[k])));
            inPart = DepthValue(s_sDepthData.data(), s_sDepthFormat, i) < s_prepassDepth[i] - 1e-6f || d > 0.004f;
         }
         else if (job.kind == "luce" || job.kind == "flasher")
         {
            // Light: the pixels it brightens (difference with the table at rest with all lights off, else the static table).
            // Flasher (R16J): brightened OR darkened (a decal drawn over the table darkens it, and the 2D game puts the
            // flasher 'over' the table, so both directions are part of the image)
            const uint16_t* const a = reinterpret_cast<const uint16_t*>(s_sColorData.data() + i * 8);
            const std::vector<uint8_t>& rif = coppia ? s_pairRef : (s_lightRef.size() == s_sColorData.size() ? s_lightRef : s_colorData);
            const uint16_t* const b = reinterpret_cast<const uint16_t*>(rif.data() + i * 8);
            float d = 0.f;
            for (int k = 0; k < 3; k++)
               d = job.kind == "luce" ? std::max(d, HalfToFloat(a[k]) - HalfToFloat(b[k])) : std::max(d, fabsf(HalfToFloat(a[k]) - HalfToFloat(b[k])));
            inPart = d > 0.004f;
         }
         else
            inPart = DepthValue(s_sDepthData.data(), s_sDepthFormat, i) < s_prepassDepth[i] - 1e-6f;
         if (inPart)
         {
            mask[i] = 1;
            x0 = std::min(x0, x);
            x1 = std::max(x1, x);
            y0 = std::min(y0, y);
            y1 = std::max(y1, y);
         }
      }
   }
   // R21O (TEST ONLY, off unless VPX_EXPORT2D_DIAG_PEZZO=<name>): what the capture of this part saw
   if (const char* const dg = std::getenv("VPX_EXPORT2D_DIAG_PEZZO"); dg != nullptr && *dg != '\0' && job.name == dg)
   {
      int inPartN = 0;
      for (const uint8_t m : mask)
         inPartN += m ? 1 : 0;
      string nomi;
      for (IEditable* p : s_drawn)
         nomi += (nomi.empty() ? "" : ", ") + p->GetName();
      PLOGI << "Export2D DIAG '" << job.name << "' job " << job.kind << " step " << job.step << ": onlyPart "
            << (s_onlyPart ? s_onlyPart->GetName() : "nessuno"s) << ", s_drawn (" << s_drawn.size() << ") " << nomi << ", pixel del pezzo PRIMA del ritaglio " << inPartN << " su "
            << w * h << " (fascia alta " << band << " righe)";
   }
   if (x1 < x0 && !allowEmpty)
      return false;
   if (x1 < x0 && job.kind == "flasher")      PLOGI << "Export2D: empty flasher '" << job.name << "' (invisible, under the table or off): no image";
   if (x1 < x0 && job.kind == "luce")
   {
      const Light* const l = static_cast<const Light*>(job.part);
      PLOGI << "Export2D: empty light '" << job.name << "' intensity " << l->m_d.m_intensity << " scale " << l->m_d.m_intensity_scale << " current " << l->m_currentIntensity
            << " locked " << l->m_lockedByLS << " bulb " << l->m_d.m_BulbLight << " visible " << l->m_d.m_visible;
   }
   const string passo = PassoDi(job.kind);
   // rotation frames and swapped images of a script part have their own names (the «shown» image is name_1 too)
   const string extra = job.kind == "script_rot" ? "_rot"s : job.kind == "script_img" ? "_img"s : IsRegistroKind(job.kind) ? "_reg"s : ""s;
   const string file = "sprite/" + passo + "/" + job.name + extra + "_" + std::to_string(job.step) + ".bin";
   int cw = 0, ch = 0;
   nlohmann::json prof; // R21A: depth of this pose of a moving part (empty for everything else)
   if (x1 >= x0)
   {
      cw = x1 - x0 + 1;
      ch = y1 - y0 + 1;
      // Cropped RGBA16F, alpha = 1 on the part pixels, 0 elsewhere (rows as stored, same origin as fondo_colore.bin)
      // PAIR (R16J3): 16 bytes per pixel - the capture (with the mask in alpha) and the reference of the same frame pair,
      // so the bake computes the difference between two pictures taken one frame apart, never against the one of the start
      std::vector<uint8_t> out((size_t)cw * ch * (coppia ? 16 : 8));
      const uint16_t one = 0x3C00, zero = 0;
      for (int y = 0; y < ch; y++)
         for (int x = 0; x < cw; x++)
         {
            const size_t si = (size_t)(y0 + y) * w + (x0 + x), di = (size_t)y * cw + x;
            uint16_t* const d = reinterpret_cast<uint16_t*>(out.data() + di * (coppia ? 16 : 8));
            const uint16_t* const src = reinterpret_cast<const uint16_t*>(s_sColorData.data() + si * 8);
            d[0] = src[0];
            d[1] = src[1];
            d[2] = src[2];
            d[3] = mask[si] ? one : zero;
            if (coppia)
            {
               const uint16_t* const r = reinterpret_cast<const uint16_t*>(s_pairRef.data() + si * 8);
               d[4] = r[0];
               d[5] = r[1];
               d[6] = r[2];
               d[7] = zero;
            }
         }
      WriteRaw(s_folder / file, out);
   }
   // R21A (08/12/2026): a POSE of a part the registry moves is not in the static prepass (so not in distanza.bin): the depth
   // of this very pose goes with its image, on the same rectangle, so the 2D game can put the ball behind it as behind a
   // part at rest. Nothing is written for a part at rest, a light, a flasher or the static table.
   if (IsRegistroKind(job.kind) && job.posaRegistro >= 0 && x1 >= x0)
      prof = WritePoseDepth(job, w, h, x0, y0, cw, ch, mask);
   std::ostringstream e;
   if (job.kind == "palla")
   {
      const Vertex3Ds& bp = s_ballPos[job.step];
      e << (s_spritesWritten[passo]++ ? ",\n" : "") << "    {\"nome\": \"palla\", \"tipo\": \"palla\", \"passo\": " << job.step << ", \"valore\": " << job.value << ", \"bx\": " << bp.x << ", \"by\": " << bp.y
        << ", \"x\": " << x0 << ", \"y\": " << y0 << ", \"w\": " << cw << ", \"h\": " << ch << ", \"file\": \"" << (cw ? file : "") << "\""
        << ", \"immagine\": " << nlohmann::json(job.pallaVariante >= 0 && job.pallaVariante < (int)s_pallaVarianti.size() ? s_pallaVarianti[job.pallaVariante].immagine : string()).dump()
        << ", \"decal_mode\": " << (job.pallaVariante >= 0 && job.pallaVariante < (int)s_pallaVarianti.size() && s_pallaVarianti[job.pallaVariante].decalMode ? 1 : 0)
        << ", \"decal\": " << nlohmann::json(job.pallaVariante >= 0 && job.pallaVariante < (int)s_pallaVarianti.size() ? s_pallaVarianti[job.pallaVariante].decal : string()).dump()
        << ", \"variante\": " << std::max(job.pallaVariante, 0) << "}";
      s_spritesJson[passo] += e.str();
      return true;
   }
   // R18D (07/12/2026): a bumper pose carries the ring offset AND the skirt tilt (degrees, m_rotx / m_roty of VPX). «valore»
   // stays the ring offset, so a package read by an old Play2D keeps working exactly as before.
   string extraGonna;
   if (job.kind == "bumper")
   {
      std::ostringstream o;
      o << ", \"anello\": " << job.value << ", \"gonna_rotx\": " << job.skirtRotX << ", \"gonna_roty\": " << job.skirtRotY;
      extraGonna = o.str();
   }
   // R18H (07/12/2026): a registry pose says WHICH pose it is (index in the list of the values of the part)
   string extraPosa;
   if (IsRegistroKind(job.kind))
      extraPosa = ", \"posa\": " + std::to_string(job.posaRegistro);
   // R20D (07/12/2026): a light image says the colour pair it was cooked with (the 2D game picks the image of the colour
   // the light has now) and the intensity really used, so the game scales by live / cooked instead of live / .vpx (the
   // table script may set a different intensity on these lights). Absent for a light with a single colour of before.
   string extraLuce;
   if (job.kind == "luce")
   {
      std::ostringstream o;
      if (job.colore >= 0)
      {
         o << ", \"colore\": " << job.colore;
         if (job.colorePieno >= 0)
            o << ", \"colore_pieno\": " << job.colorePieno;
      }
      if (s_luceCotta > 0.f)
         o << ", \"intensita_cotta\": " << s_luceCotta;
      // R20D: a light the script moves says where the image was baked (the final export runs in a run of its own, so this
      // is how it learns the «rif» of the part without a second bake)
      if (const auto itr = s_luciRegistro.find(job.name); itr != s_luciRegistro.end() && itr->second.mobile)
         o << ", \"rif\": [" << itr->second.rifX << ", " << itr->second.rifY << ", " << itr->second.rifZ << "]";
      extraLuce = o.str();
   }
   e << (s_spritesWritten[passo]++ ? ",\n" : "") << "    {\"nome\": \"" << job.name << "\", \"tipo\": \"" << job.kind << "\", \"passo\": " << job.step << ", \"valore\": " << job.value
     << extraGonna << extraPosa << extraLuce
     << ", \"x\": " << x0 << ", \"y\": " << y0 << ", \"w\": " << cw << ", \"h\": " << ch << ", \"file\": \"" << (cw ? file : "") << "\""
     << (coppia ? ", \"doppia\": 1" : "") << (prof.empty() ? ""s : ", \"prof\": " + prof.dump()) << "}";
   s_spritesJson[passo] += e.str();
   s_pairValid = false; // used: the next part must have its own reference
   return true;
}

static void OnSpriteFrameSubmitted(uint32_t frameIdx)
{
   std::lock_guard lock(s_mutex);
   if (s_sphase != SPhase::Capturing || s_sReadyFrame == UINT32_MAX || frameIdx < s_sReadyFrame)
      return;
   const SpriteJob& job = s_jobs[s_jobIdx];
   s_sReadyFrame = UINT32_MAX;
   if (!SaveSprite(job, s_retrying || job.kind != "luce"))
   {
      // Empty light: redo it once, waiting longer (state changes may need a few more frames to show)
      s_retrying = true;
      s_waitFrames = WAIT_FRAMES * 4;
      PLOGI << "Export2D: light '" << job.name << "' empty, retrying";
      return;
   }
   s_retrying = false;
   s_jobIdx++;
   s_sphase = SPhase::Ready;
}

#endif

void RequestCapture(RenderDevice* rd, RenderTarget* staticPrepass, const ModelViewProj& mvp)
{
#if defined(ENABLE_BGFX)
   if (!IsEnabled() || !staticPrepass)
      return;
   {
      std::lock_guard lock(s_mutex);
      if (s_state != State::Idle)
         return;
      s_state = State::Waiting;
      s_readyFrame = UINT32_MAX;
      s_view = mvp.GetView(0);
      s_proj = mvp.GetProj(0);
   }
   PLOGI << "Export2D: capture requested";
   rd->AddEndOfFrameCmd([rd, rt = staticPrepass]()
      {
         const uint16_t w = (uint16_t)rt->GetWidth(), h = (uint16_t)rt->GetHeight();
         s_width = w;
         s_height = h;
         s_colorFormat = rt->GetCoreColorFormat();
         s_depthFormat = rt->GetCoreDepthFormat();
         s_colorTex = bgfx::createTexture2D(w, h, false, 1, s_colorFormat, BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);
         s_depthTex = bgfx::createTexture2D(w, h, false, 1, s_depthFormat, BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK);
         s_colorData.resize((size_t)w * h * BytesPerPixel(s_colorFormat));
         s_depthData.resize((size_t)w * h * BytesPerPixel(s_depthFormat));
         rd->NextView();
         auto region = [w, h](bgfx::TextureHandle t)
         {
            bgfx::TextureRegion r;
            r.init(t, 0, 0, w, h);
            r.mip = 0;
            r.z = 0;
            r.depth = 1;
            return r;
         };
         bgfx::blit(rd->m_activeViewId, region(s_colorTex), region(rt->GetCoreColorTexture()));
         bgfx::blit(rd->m_activeViewId, region(s_depthTex), region(rt->GetCoreDepthTexture()));
         const uint32_t f1 = bgfx::read(region(s_colorTex), s_colorData.data());
         const uint32_t f2 = bgfx::read(region(s_depthTex), s_depthData.data());
         std::lock_guard lock(s_mutex);
         s_readyFrame = std::max(f1, f2);
         PLOGI << "Export2D: readback scheduled " << w << "x" << h << " color " << FormatName(s_colorFormat) << " depth " << FormatName(s_depthFormat)
               << " ready at frame " << s_readyFrame;
      });
#endif
}

void OnFrameSubmitted(uint32_t frameIdx)
{
#if defined(ENABLE_BGFX)
   if (s_enabled != 1)
      return;
   OnSpriteFrameSubmitted(frameIdx);
   if (s_passo == "foto")
      OnFotoFrameSubmitted(frameIdx);
   if (s_passo == "schermo")
      OnSchermoFrameSubmitted(frameIdx);
   {
      std::lock_guard lock(s_mutex);
      if (s_state != State::Waiting || frameIdx < s_readyFrame)
         return;
      s_state = State::Done;
   }
   // Fingerprints of this run: the view (camera matrices + size) and the static table (its depth)
   {
      uint64_t h = Fnv(&s_width, sizeof(s_width));
      h = Fnv(&s_height, sizeof(s_height), h);
      h = Fnv(&s_view.m[0][0], sizeof(float) * 16, h);
      s_visualeId = HexId(Fnv(&s_proj.m[0][0], sizeof(float) * 16, h));
      s_fondoId = HexId(Fnv(s_depthData.data(), s_depthData.size()));
   }
   PLOGI << "Export2D: step " << s_passo << ", view " << s_visualeId << ", static table " << s_fondoId;
   if (Passo("fondo"))
      WriteFiles();
   bgfx::destroy(s_colorTex);
   bgfx::destroy(s_depthTex);
   s_colorTex = s_depthTex = BGFX_INVALID_HANDLE;
   // R17A photo test: the camera and the size of the bake are known now, the photos start in BeforeRender and the app is
   // closed at the end of the list. Nothing of the asset register is touched: no baking step was run.
   if (s_passo == "foto" || s_passo == "schermo")
      return;
   if (s_passo == "esporta" || s_passo == "fondo")
   {
      if (s_passo == "esporta" && CheckRegister())
         BakeFinal();
      else
         UpdateRegister();
      if (g_pplayer)
         g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   StartSpritePhase();
#endif
}


// Side-by-side measurement for Pinball Editor 2D (VPX_MISURA2D=spec.json, 2026-11-28). VPX is only a black box here:
// test shots are played in the real table and the results (numbers only) are written to a file, so the editor can set
// its own engine by measuring, without using VPX code. Spec: {"uscita": file, "attesa_ms": ms before the first test,
// "prove": [{"nome", "tipo": "palla"|"paletta", "x", "y", "z", "vx", "vy" (VPU and VPU/VPT), "paletta": name,
// "premi_ms", "lascia_ms", "durata_ms", "passo_ms"}]}. Each test records ball position/speed or flipper angle.
static int s_misura = -1;
static nlohmann::json s_misSpec, s_misOut;
static size_t s_misTest = 0;
static uint32_t s_misStart = 0;
static Ball* s_misBall = nullptr;
static nlohmann::json s_misRec;
static uint64_t s_misCaso = 0;   // VPX random state before the cycle of the current step (MeasureBeforeCycle)

bool IsMeasuring()
{
   static const bool measuring = [] { const char* const v = std::getenv("VPX_MISURA2D"); return v != nullptr && *v != 0; }();
   return measuring;
}

// 2026-12-17: state of the VBScript random generator (24 bit, Rnd(0) * 2^24) at the start of the current step, before the
// timers of the step (-1: unknown). Table scripts draw Rnd in timers and hit events (e.g. a random jump of the ball on
// targets) and seed it with the clock (Randomize): without it a replay of a shot can not draw the same numbers.
static int64_t s_misRnd = -1;

void MeasureBeforeTimers()
{
   if (s_misura != 1)
      return;
   double v = 0.;
   s_misRnd = (g_pplayer && g_pplayer->m_scriptInterpreter && g_pplayer->m_scriptInterpreter->EvaluateNumber("Rnd(0)", v)) ? (int64_t)std::llround(v * 16777216.0) : -1;
}

void MeasureBeforeCycle()
{
   if (s_misura == 1)
      s_misCaso = mwc64x_state;
}

static FlipperMoverObject* MisFlipper(const string& name)
{
   for (HitObject* ho : g_pplayer->m_physics->GetHitObjects())
      if (ho && ho->GetType() == eFlipper && ho->m_editable && ho->m_editable->GetName() == name)
         return &static_cast<HitFlipper*>(ho)->m_flipperMover;
   return nullptr;
}

// Spinner or gate of the test (angle and angular speed recorded like a flipper's)
static void MisSwing(const string& name, SpinnerMoverObject*& sm, GateMoverObject*& gm)
{
   sm = nullptr;
   gm = nullptr;
   if (name.empty())
      return;
   for (HitObject* ho : g_pplayer->m_physics->GetHitObjects())
      if (ho && ho->m_editable && ho->m_editable->GetName() == name)
      {
         if (ho->GetType() == eSpinner && dynamic_cast<HitSpinner*>(ho))
            sm = &static_cast<HitSpinner*>(ho)->m_spinnerMover;
         else if (ho->GetType() == eGate && dynamic_cast<HitGate*>(ho))
            gm = &static_cast<HitGate*>(ho)->m_gateMover;
      }
}

// Target of the test (2026-11-29): reset standing at the start, its dropped state and drop offset recorded
static HitTarget* MisTarget(const string& name)
{
   if (name.empty())
      return nullptr;
   for (IEditable* part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemHitTarget && part->GetName() == name)
         return static_cast<HitTarget*>(part);
   return nullptr;
}

// Plunger of the test (pulled at "tira_ms", released at "lascia_ms", tip position recorded)
static HitPlunger* MisPlunger(const string& name)
{
   if (name.empty())
      return nullptr;
   for (HitObject* ho : g_pplayer->m_physics->GetHitObjects())
      if (ho && ho->GetType() == ePlunger && ho->m_editable && ho->m_editable->GetName() == name && dynamic_cast<HitPlunger*>(ho))
         return static_cast<HitPlunger*>(ho);
   return nullptr;
}

void MeasureStep()
{
   if (s_misura < 0)
   {
      const char* const v = std::getenv("VPX_MISURA2D");
      s_misura = 0;
      if (v && *v)
      {
         std::ifstream f(v);
         s_misSpec = nlohmann::json::parse(f, nullptr, false);
         s_misura = s_misSpec.is_object() ? 1 : 0;
         s_misOut = { { "prove", nlohmann::json::array() } };
         PLOGI << "Misura2D: " << (s_misura ? "spec loaded" : "spec unreadable") << " from " << v;
      }
   }
   if (s_misura != 1 || !g_pplayer || !g_pplayer->m_physics)
      return;
   const uint32_t now = g_pplayer->m_time_msec;
   const nlohmann::json& tests = s_misSpec["prove"];
   if (now < s_misSpec.value("attesa_ms", 4000u))
      return;
   if (s_misTest >= tests.size())
   {
      std::ofstream f(s_misSpec.value("uscita", string("misura2d.json")), std::ios::trunc);
      f << s_misOut.dump() << "\n";
      PLOGI << "Misura2D: " << tests.size() << " tests written";
      s_misura = 2;
      g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
      return;
   }
   const nlohmann::json& t = tests[s_misTest];
   const string fname = t.value("paletta", string());
   FlipperMoverObject* const fm = fname.empty() ? nullptr : MisFlipper(fname);
   SpinnerMoverObject* sm;
   GateMoverObject* gm;
   MisSwing(t.value("pezzo", string()), sm, gm);
   HitPlunger* const hp = MisPlunger(t.value("molla", string()));
   HitTarget* const tg = MisTarget(t.value("bersaglio", string()));
   if (s_misStart == 0)
   {
      s_misStart = now;
      s_misRec = { { "nome", t.value("nome", string()) }, { "tipo", t.value("tipo", string()) }, { "campioni", nlohmann::json::array() } };
      if (t.value("tipo", string()) == "kicker")
      {
         // ball created inside a kicker of the table, then kicked with the numbers written in the table script
         for (IEditable* part : g_pplayer->m_ptable->GetParts())
            if (part->GetItemType() == eItemKicker && part->GetName() == t.value("kicker", string()))
            {
               IBall* ib = nullptr;
               static_cast<Kicker*>(part)->CreateBall(&ib);
               if (!g_pplayer->m_vball.empty())
                  s_misBall = g_pplayer->m_vball.back();
               if (ib)
                  ib->Release();
            }
      }
      if (tg)
      {
         tg->m_d.m_isDropped = false;
         tg->SetAnimOffsetForExport2D(0.f);
      }
      if (t.value("tipo", string()) == "palla")
         s_misBall = g_pplayer->CreateBall(t.value("x", 0.f), t.value("y", 0.f), t.value("z", 0.f), t.value("vx", 0.f), t.value("vy", 0.f), 0.f,
            t.value("raggio", 25.f), t.value("massa", 1.f));
      if (fm)
         s_misRec["angolo_inizio"] = RADTOANG(fm->m_angleStart), s_misRec["angolo_fine"] = RADTOANG(fm->m_angleEnd);
   }
   const uint32_t el = now - s_misStart;
   // random state before the cycle of this ms (el 0 = before the test: unused), as two 32 bit halves (JSON readers with
   // doubles lose the low bits of a 64 bit number): the replay sets it before its own step el
   if (el > 0)
   {
      if (!s_misRec.contains("caso"))
         s_misRec["caso"] = nlohmann::json::array();
      s_misRec["caso"].push_back({ el, (uint32_t)(s_misCaso >> 32), (uint32_t)(s_misCaso & 0xFFFFFFFFull) });
      // 2026-12-17: VBScript random state at the start of this step (before its timers), when known
      if (s_misRnd >= 0)
      {
         if (!s_misRec.contains("rnd"))
            s_misRec["rnd"] = nlohmann::json::array();
         s_misRec["rnd"].push_back({ el, s_misRnd });
      }
      // 2026-12-17: the balls of the table when they change (count or locked state), with position and velocity: the
      // replay can check that the script created, released or removed the same balls (each ball costs random draws)
      nlohmann::json pall = nlohmann::json::array();
      for (const Ball* const pb : g_pplayer->m_vball)
      {
         const HitBall* const b = &pb->m_hitBall;
         pall.push_back({ b->m_d.m_pos.x, b->m_d.m_pos.y, b->m_d.m_pos.z, b->m_d.m_vel.x, b->m_d.m_vel.y, b->m_d.m_vel.z, b->m_d.m_lockedInKicker ? 1 : 0 });
      }
      static size_t s_ultimeN = (size_t)-1;
      static int s_ultimiPresi = -1;
      int presi = 0;
      for (const Ball* const pb : g_pplayer->m_vball)
         presi += pb->m_hitBall.m_d.m_lockedInKicker ? 1 : 0;
      if (!s_misRec.contains("palline"))
         s_ultimeN = (size_t)-1, s_misRec["palline"] = nlohmann::json::array();
      if (g_pplayer->m_vball.size() != s_ultimeN || presi != s_ultimiPresi)
      {
         s_misRec["palline"].push_back({ el, pall });
         s_ultimeN = g_pplayer->m_vball.size();
         s_ultimiPresi = presi;
      }
   }
   if (s_misBall && std::find(g_pplayer->m_vball.begin(), g_pplayer->m_vball.end(), s_misBall) == g_pplayer->m_vball.end())
   {
      s_misBall = nullptr; // removed by the table script (drain, kicker): the test ends here
      s_misRec["tolta_dallo_script_ms"] = el;
   }
   if (fm && t.contains("premi_ms") && el >= t.value("premi_ms", 0u) && !s_misRec.contains("premuto_ms"))
   {
      fm->SetSolenoidState(true), s_misRec["premuto_ms"] = el;
      // 2026-12-18: the live physics values of the flipper when the test presses it (the table script may have
      // changed them in Init or in timers: Strength, EOSTorque, RampUp...), so a 2D engine can check it uses the same.
      const FlipperData& fd = fm->m_pflipper->m_d;
      s_misRec["fisica_paletta"] = { { "strength", fd.m_strength }, { "eostorque", fd.m_torqueDamping },
         { "eostorqueangle", fd.m_torqueDampingAngle }, { "return", fd.m_return }, { "rampup", fd.m_rampUp },
         { "elasticity", fd.m_elasticity }, { "elasticityfalloff", fd.m_elasticityFalloff }, { "friction", fd.m_friction },
         { "mass", fd.m_mass }, { "startangle", fd.m_StartAngle }, { "endangle", fd.m_EndAngle },
         { "overridephysics", fd.m_OverridePhysics } };
   }
   if (fm && t.contains("lascia_ms") && el >= t.value("lascia_ms", 0u) && !s_misRec.contains("lasciato_ms"))
      fm->SetSolenoidState(false), s_misRec["lasciato_ms"] = el;
   if (hp && t.contains("tira_ms") && el >= t.value("tira_ms", 0u) && !s_misRec.contains("tirato_ms"))
      static_cast<Plunger*>(hp->m_pplunger)->PullBack(), s_misRec["tirato_ms"] = el;
   if (hp && t.contains("lascia_ms") && el >= t.value("lascia_ms", 0u) && !s_misRec.contains("lasciato_ms"))
      static_cast<Plunger*>(hp->m_pplunger)->Fire(), s_misRec["lasciato_ms"] = el;
   if (t.value("tipo", string()) == "kicker" && el >= t.value("calcio_ms", 300u) && !s_misRec.contains("calciato_ms"))
   {
      for (IEditable* part : g_pplayer->m_ptable->GetParts())
         if (part->GetItemType() == eItemKicker && part->GetName() == t.value("kicker", string()))
            static_cast<Kicker*>(part)->Kick(t.value("angolo", 0.f), t.value("forza", 10.f), t.value("inclinazione", 0.f));
      s_misRec["calciato_ms"] = el;
   }
   if (el % std::max(1u, t.value("passo_ms", 5u)) == 0)
   {
      nlohmann::json c = { el };
      if (s_misBall)
      {
         const vec3& p = s_misBall->GetPosition();
         const vec3& v = s_misBall->GetVelocity();
         c.push_back(p.x), c.push_back(p.y), c.push_back(p.z), c.push_back(v.x), c.push_back(v.y);
         // 3D state of the ball in a separate list (the columns of "campioni" stay as they are):
         // [ms, vz, angular momentum x, y, z], to compare the vertical motion and the spin step by step
         const Vertex3Ds& am = s_misBall->m_hitBall.m_angularmomentum;
         if (!s_misRec.contains("palla3d"))
            s_misRec["palla3d"] = nlohmann::json::array();
         s_misRec["palla3d"].push_back({ el, v.z, am.x, am.y, am.z });
      }
      if (fm)
         c.push_back(RADTOANG(fm->m_angleCur)), c.push_back(RADTOANG(fm->m_angleSpeed));
      if (sm)
         c.push_back(RADTOANG(sm->m_angle)), c.push_back(RADTOANG(sm->m_anglespeed));
      if (gm)
         c.push_back(RADTOANG(gm->m_angle)), c.push_back(RADTOANG(gm->m_anglespeed));
      if (hp)
         c.push_back(hp->m_plungerMover.m_pos), c.push_back(hp->m_plungerMover.m_speed);
      if (tg)
         c.push_back(tg->m_d.m_isDropped ? 1 : 0), c.push_back(tg->GetAnimOffset());
      s_misRec["campioni"].push_back(c);
   }
   if (el >= t.value("durata_ms", 1000u))
   {
      if (fm)
         fm->SetSolenoidState(false);
      if (s_misBall)
         g_pplayer->DestroyBall(s_misBall);
      else if (t.value("tipo", string()) == "palla" && !s_misRec.contains("tolta_dallo_script_ms"))
         s_misRec["tolta_dallo_script_ms"] = el;
      s_misBall = nullptr;
      s_misOut["prove"].push_back(s_misRec);
      s_misStart = 0;
      s_misTest++;
      s_misSpec["attesa_ms"] = now + s_misSpec.value("pausa_ms", 400u); // flipper back at rest before the next test
   }
}

}
