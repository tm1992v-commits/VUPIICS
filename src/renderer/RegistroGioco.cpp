// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// RegistroGioco: see RegistroGioco.h
//
// Design notes (R18G, 07/12/2026):
//  - the hook is one call in Player::PrepareFrame (player.cpp), right after FireTimers(-1), i.e. after the animations of
//    the parts (Player::PrepareFrame, the loop of UpdateAnimation) and after the New Frame script event;
//  - two reading routes, both generic: A) public members (engine state + BaseProperty + the main visual data of each
//    type), B) IDispatch on the very properties the table script assigns (NAME.PROPERTY = ... and PROPERTY of a For Each
//    loop variable), so nothing depends on a table or a part name;
//  - only the CHANGES are written, with the instant in ms, the part, the field, the value (numbers at 4 decimals);
//  - the scenario is fixed by time and by the parts that have an event (no table name): attract mode, coin + start
//    through the same KeyDown/KeyUp the input manager sends, one Hit event every 250 ms for every hit object with events,
//    the flippers pressed twice, the ball lost (only if the table loses it), then the file and the end of the game.

#include "core/stdafx.h"
#include "RegistroGioco.h"

#include "core/player.h"
#include "core/ScriptInterpreter.h"
#include "core/dispid.h"
#include "parts/ball.h"
#include "parts/bumper.h"
#include "parts/decal.h"
#include "parts/flasher.h"
#include "parts/flipper.h"
#include "parts/gate.h"
#include "parts/hittarget.h"
#include "parts/kicker.h"
#include "parts/light.h"
#include "parts/pintable.h"
#include "parts/plunger.h"
#include "parts/primitive.h"
#include "parts/ramp.h"
#include "parts/rubber.h"
#include "parts/spinner.h"
#include "parts/surface.h"
#include "parts/textbox.h"
#include "parts/trigger.h"
#include "physics/collide.h"
#include "physics/collideex.h"
#include "physics/hitflipper.h"
#include "physics/hitplunger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>

namespace RegistroGioco
{

// ---------------------------------------------------------------------------------------------------------------------
// Switch and output

static int s_attivo = -1;
static std::filesystem::path s_cartella;

bool Attivo()
{
   if (s_attivo < 0)
   {
      const char* const passo = std::getenv("VPX_EXPORT2D_PASSO");
      const char* const cart = std::getenv("VPX_EXPORT2D");
      s_attivo = (passo && string(passo) == "registra" && cart && *cart) ? 1 : 0;
      if (s_attivo)
         s_cartella = std::filesystem::path(cart);
   }
   return s_attivo == 1;
}

static string Num(const float v)
{
   char b[64];
   snprintf(b, sizeof(b), "%.4f", (double)v);
   return string(b);
}
static string NumI(const int v)
{
   char b[32];
   snprintf(b, sizeof(b), "%d", v);
   return string(b);
}
static string Bsi(const bool v) { return v ? string("1") : string("0"); }

// ---------------------------------------------------------------------------------------------------------------------
// The registry: only the changes

struct Evento
{
   uint32_t t;
   string pezzo;
   string tipo;
   string campo;
   string valore;
};
static std::vector<Evento> s_eventi;
static std::map<string, std::map<string, string>> s_prec; // part -> field -> last value seen
static bool s_inizializzato = false;                      // the first frame only fills the previous values
static uint32_t s_adesso = 0;
static uint32_t s_t0 = 0;
static int s_fotogrammi = 0;
static uint32_t s_fine_ultimo = 0;

// ---------------------------------------------------------------------------------------------------------------------
// R20A: COVERAGE of the visual states seen by the explorer.
//
// A state is a triple (part, field, value). Writing every 4-decimal value as a new state is useless: an animation that
// walks through 1000 values would give 1000 "states" for a single visual pose. As in R18H the values are clustered: a
// number is a NEW state only when it is farther than the cluster step from every representative already stored for that
// field. The step is the larger of a floor that depends on the kind of field and range/48 (48 = REGISTRO_MAX_POSE_PEZZO,
// the cap of R18H), so one field can never give hundreds of "states". No table name, no part name: the kind is guessed
// from the field name only.
struct StatoCampo
{
   std::vector<double> rappr;    // representatives already counted (at most 512)
   double mn = 1e30, mx = -1e30; // observed run of the field, used for the step (runa/48)
   double pavimento = 0.0;       // R20B: cap of the step for the kind of field, only while the run is smaller than it
   double ultimo = 0.0;          // R20B: last value RECORDED (a new minimum/maximum is pushed past half a step)
   bool visto = false;           // R20B: first value of the field already taken
   string campo;                 // R20B: field name, to know its kind (angle/scale/units)
   std::set<string> testi;       // distinct non numeric values (images, text, names)
};
static std::map<string, StatoCampo> s_stati;
static size_t s_statiDistinti = 0;
static size_t s_cambiScartati = 0; // R20A: changes filtered out because they were not a new visual state
static uint32_t s_ultimoStatoNuovo = 0;
static std::vector<std::pair<uint32_t, size_t>> s_curva; // game ms -> distinct states at that instant
static uint32_t s_prossimaCurva = 0;

// R20B (E): the cap of the step for a kind of field. It is NOT the step any more: it only stops the first frames of a
// ramp (whose run is still almost zero) from flooding the registry, see PassoDiCampo. The kinds are guessed from the
// field name only, never from a table or a part name.
static double PavimentoCampo(const char* const campo)
{
   string c = campo ? string(campo) : string();
   std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
   const bool angolo = c.find("rot") != string::npos || c.find("angle") != string::npos || c.find("angolo") != string::npos;
   const bool scala = c.find("intensit") != string::npos || c.find("intensity") != string::npos || c.find("alpha") != string::npos
      || c.find("scale") != string::npos || c.find("falloff") != string::npos;
   if (angolo)
      return 1.0; // degrees
   if (scala)
      return 0.02;
   return 0.5; // table units: position, height, width, radius
}

// R20B (E): the STEP of a numeric field is relative to the RUN the field really makes (run/48, 48 = the pose cap of
// R18H), never an absolute threshold taken from the kind of field. R20A used max(pavimento del tipo, run/48) with the
// pavimento 0.02 for intensity/alpha/scale, so a field going from 0.01 to 0 (a table script writing
// DefaultBulbIntensityScale) stayed INSIDE that floor and its two states were never recorded. The pavement now survives
// only as a cap while the run is smaller than it (runa/4), which keeps the first frames of a ramp from flooding.
static double PassoDiCampo(const StatoCampo& s)
{
   const double runa = s.mx - s.mn;
   if (!(runa > 0.0))
      return 0.0;
   return std::max(runa / 48.0, std::min(s.pavimento, runa / 4.0));
}

// R20B (E): ONE place decides what a NEW STATE is, both for the count and for the record. R20A had two copies of the
// rule (Copertura() for the count, PassoDiCampo()+Val() for the record) with two different criteria, which is exactly
// how the loss went unnoticed. Rules: a non numeric value (image, text, name, boolean spelled as text) is a new state
// for EVERY distinct value; a number is a new state for the first value, for every new minimum/maximum (the bake reads
// min/max, so they must be in the registry) and for every value farther than the step from every representative
// already stored. An oscillation (a light going up and down, a ball going back and forth) is not progress.
// R20C (13): the fields that are NOT continuous quantities. A colour, a state, a flag or an enum code is a VALUE, not a
// point of a run: every different value is a visual state, and treating it as a number loses it (a colour 55295 inside a
// run 0..16.724.530 was «near 0» and went to cambi_scartati: the gold halo never reached the 2D bake). The step filter
// stays for the real quantities only (positions, angles, heights, intensities, falls, sizes).
static bool CampoDiscreto(const char* const campo)
{
   string c = campo ? string(campo) : string();
   std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
   static const char* const CODICI[] = { "color", "state", "enabled", "visible", "collidable", "dropped", "decalmode", "mode" };
   for (const char* const k : CODICI)
      if (c.find(k) != string::npos)
         return true;
   return false;
}

static bool NuovoStato(const string& pezzo, const char* const campo, const string& v)
{
   const string nome = campo ? string(campo) : string();
   StatoCampo& s = s_stati[pezzo + "|" + nome];
   char* fine = nullptr;
   const double d = strtod(v.c_str(), &fine);
   const bool numerico = fine && *fine == 0 && !v.empty();
   bool nuovo = false;
   // R20C (13): a discrete field is compared by VALUE, never by distance: 55295 is a new state even if it is close to 0.
   if (!numerico || CampoDiscreto(campo))
      nuovo = s.testi.insert(v).second;
   else if (!s.visto)
   {
      s.visto = true;
      s.pavimento = PavimentoCampo(campo);
      s.campo = nome;
      s.mn = s.mx = s.ultimo = d;
      s.rappr.push_back(d);
      nuovo = true;
   }
   else
   {
      const bool estremo = d < s.mn || d > s.mx;
      s.mn = std::min(s.mn, d);
      s.mx = std::max(s.mx, d);
      const double passo = PassoDiCampo(s);
      bool vicino = false;
      for (const double r : s.rappr)
         if (std::fabs(r - d) <= passo)
         {
            vicino = true;
            break;
         }
      if (estremo && (!vicino || std::fabs(d - s.ultimo) > passo * 0.5))
      {
         // a new minimum/maximum: always reported (the bake needs the real extremes), the representative is only
         // stored when it is far enough, so a slow ramp does not fill the 512 slots with near-identical values
         if (!vicino && s.rappr.size() < 512)
            s.rappr.push_back(d);
         nuovo = true;
      }
      else if (!vicino && s.rappr.size() < 512)
      {
         s.rappr.push_back(d);
         nuovo = true;
      }
      if (nuovo)
         s.ultimo = d;
   }
   if (nuovo)
   {
      s_statiDistinti++;
      s_ultimoStatoNuovo = s_adesso;
   }
   return nuovo;
}

static void Val(const string& pezzo, const string& tipo, const char* campo, const string& v)
{
   std::map<string, string>& m = s_prec[pezzo];
   const auto it = m.find(campo);
   if (it == m.end())
   {
      m.emplace(campo, v);
      // R20A: the state at time 0 is recorded too. Part of the visual state is set by the script before the first frame
      // (Table1_Init: ball image and decals, lights, poses) and the old code skipped exactly that first sight, so the
      // initial change was lost and the whole initial state of the table was invisible to the registry.
      s_eventi.push_back({ s_adesso, pezzo, tipo, campo, v });
      NuovoStato(pezzo, campo, v);
      return;
   }
   if (it->second == v)
      return;
   // R20B (E): NuovoStato() is the ONLY rule (first value, new minimum/maximum, every exit from the step, every
   // distinct non numeric value). The reference stays the last RECORDED value, so a slow drift is recorded as soon as it
   // moves by one step. A change that is not a new state is only counted: this is what keeps ball positions and the
   // other every-frame fields from flooding the registry, and no value of interest is lost any more.
   if (!NuovoStato(pezzo, campo, v))
   {
      s_cambiScartati++;
      return; // a state already seen: not recorded (an oscillation is not progress)
   }
   it->second = v;
   s_eventi.push_back({ s_adesso, pezzo, tipo, campo, v });
}

static const char* TipoNome(const ItemTypeEnum t)
{
   switch (t)
   {
   case eItemRamp: return "rampa";
   case eItemSurface: return "superficie";
   case eItemPrimitive: return "primitiva";
   case eItemLight: return "luce";
   case eItemFlasher: return "flasher";
   case eItemBumper: return "bumper";
   case eItemHitTarget: return "bersaglio";
   case eItemTrigger: return "trigger";
   case eItemSpinner: return "spinner";
   case eItemGate: return "cancello";
   case eItemFlipper: return "flipper";
   case eItemPlunger: return "lanciatore";
   case eItemKicker: return "kicker";
   case eItemRubber: return "gomma";
   case eItemDecal: return "decal";
   case eItemTextbox: return "testo";
   case eItemDispReel: return "rullo";
   case eItemTimer: return "timer";
   case eItemPartGroup: return "gruppo";
   case eItemBall: return "palla";
   default: return "altro";
   }
}

// Route A: the public members. Engine state first (what moves by itself), then the visual data the script can write.
static void LeggiPezzo(IEditable* const p, const string& nome, const string& tipo)
{
   switch (p->GetItemType())
   {
   case eItemRamp:
   {
      Ramp* const r = static_cast<Ramp*>(p);
      Val(nome, tipo, "Visible", Bsi(r->m_d.m_visible));
      Val(nome, tipo, "Image", r->m_d.m_szImage);
      Val(nome, tipo, "HeightBottom", Num(r->m_d.m_heightbottom));
      Val(nome, tipo, "HeightTop", Num(r->m_d.m_heighttop));
      Val(nome, tipo, "WidthBottom", Num(r->m_d.m_widthbottom));
      Val(nome, tipo, "WidthTop", Num(r->m_d.m_widthtop));
      Val(nome, tipo, "LeftWallHeight", Num(r->m_d.m_leftwallheight));
      Val(nome, tipo, "RightWallHeight", Num(r->m_d.m_rightwallheight));
      break;
   }
   case eItemSurface:
   {
      Surface* const s = static_cast<Surface*>(p);
      Val(nome, tipo, "Visible", Bsi(s->m_d.m_topBottomVisible));
      Val(nome, tipo, "Image", s->m_d.m_szImage);
      Val(nome, tipo, "SideImage", s->m_d.m_szSideImage);
      Val(nome, tipo, "HeightBottom", Num(s->m_d.m_heightbottom));
      Val(nome, tipo, "HeightTop", Num(s->m_d.m_heighttop));
      Val(nome, tipo, "Disabled", Bsi(s->m_disabled)); // the script's Enabled / TimerEnabled / Disabled
      break;
   }
   case eItemPrimitive:
   {
      Primitive* const pr = static_cast<Primitive*>(p);
      Val(nome, tipo, "Visible", Bsi(pr->m_d.m_visible));
      Val(nome, tipo, "Image", pr->m_d.m_szImage);
      Val(nome, tipo, "X", Num(pr->m_d.m_vPosition.x));
      Val(nome, tipo, "Y", Num(pr->m_d.m_vPosition.y));
      Val(nome, tipo, "Z", Num(pr->m_d.m_vPosition.z));
      Val(nome, tipo, "SizeX", Num(pr->m_d.m_vSize.x));
      Val(nome, tipo, "SizeY", Num(pr->m_d.m_vSize.y));
      Val(nome, tipo, "SizeZ", Num(pr->m_d.m_vSize.z));
      static const char* const MOV[9] = { "RotX", "RotY", "RotZ", "TransX", "TransY", "TransZ", "ObjRotX", "ObjRotY", "ObjRotZ" };
      for (int i = 0; i < 9; i++)
         Val(nome, tipo, MOV[i], Num(pr->m_d.m_aRotAndTra[i]));
      Val(nome, tipo, "Color", NumI((int)pr->m_d.m_color));
      Val(nome, tipo, "Alpha", Num(pr->m_d.m_alpha));
      // the mesh animation frame (m_currentFrame) is a private member of Primitive with no getter: not recorded here
      break;
   }
   case eItemLight:
   {
      Light* const l = static_cast<Light*>(p);
      Val(nome, tipo, "Visible", Bsi(l->m_d.m_visible));
      Val(nome, tipo, "Image", l->m_d.m_szImage);
      Val(nome, tipo, "State", Num(l->m_d.m_state));
      Val(nome, tipo, "Color", NumI((int)l->m_d.m_color));
      // R20D (07/12/2026): the FULL colour of the light (ColorFull) and the PAIR of the two colours the script leaves on
      // the light (field «Colori», value "color/colorfull"). The bake gives one image per colour, so it must know which
      // full colour belongs to which colour. Both are codes: Val() records every distinct value (R20C). The pair is
      // written AFTER the two colours, so at time 0 it already holds the colours read from the .vpx.
      Val(nome, tipo, "ColorFull", NumI((int)l->m_d.m_color2));
      Val(nome, tipo, "Colori", NumI((int)l->m_d.m_color) + "/" + NumI((int)l->m_d.m_color2));
      Val(nome, tipo, "IntensityScale", Num(l->m_d.m_intensity_scale));
      Val(nome, tipo, "Intensita", Num(l->m_currentIntensity)); // engine: what the light really emits now
      // R20D: the lights a table script MOVES (X / Y and the height of the bulb halo) and its falloff. X, Y, height and
      // falloff are continuous quantities (the step filter of NuovoStato applies); without X/Y the bake cannot know that a
      // light moves, and without BulbHaloHeight / Falloff it cannot say how tall and how wide the halo it bakes is.
      Val(nome, tipo, "X", Num(l->m_d.m_vCenter.x));
      Val(nome, tipo, "Y", Num(l->m_d.m_vCenter.y));
      Val(nome, tipo, "BulbHaloHeight", Num(l->m_d.m_bulbHaloHeight));
      Val(nome, tipo, "Falloff", Num(l->m_d.m_falloff));
      break;
   }
   case eItemFlasher:
   {
      Flasher* const f = static_cast<Flasher*>(p);
      Val(nome, tipo, "Visible", Bsi(f->m_d.m_isVisible));
      Val(nome, tipo, "Image", f->m_d.m_szImageA);
      Val(nome, tipo, "ImageB", f->m_d.m_szImageB);
      Val(nome, tipo, "Color", NumI((int)f->m_d.m_color));
      break;
   }
   case eItemBumper:
   {
      Bumper* const b = static_cast<Bumper*>(p);
      Val(nome, tipo, "Visible", Bsi(b->m_d.m_visible));
      Val(nome, tipo, "Image", b->m_d.m_szImage);
      Val(nome, tipo, "RingVisible", Bsi(b->m_d.m_ringVisible));
      Val(nome, tipo, "SkirtVisible", Bsi(b->m_d.m_skirtVisible));
      Val(nome, tipo, "Radius", Num(b->m_d.m_radius));
      Val(nome, tipo, "HeightScale", Num(b->m_d.m_heightScale));
      if (const BumperHitCircle* const hc = b->GetHitCircle())
         Val(nome, tipo, "Anello", Num(hc->m_bumperanim_ringAnimOffset)); // engine: ring drop of the hit
      Val(nome, tipo, "GonnaRotX", Num(b->GetSkirtRotXForExport2D()));    // engine: skirt tilt of the hit
      Val(nome, tipo, "GonnaRotY", Num(b->GetSkirtRotYForExport2D()));
      break;
   }
   case eItemHitTarget:
   {
      HitTarget* const t = static_cast<HitTarget*>(p);
      Val(nome, tipo, "Visible", Bsi(t->m_d.m_visible));
      Val(nome, tipo, "Image", t->m_d.m_szImage);
      Val(nome, tipo, "IsDropped", Bsi(t->m_d.m_isDropped));
      Val(nome, tipo, "X", Num(t->m_d.m_vPosition.x));
      Val(nome, tipo, "Y", Num(t->m_d.m_vPosition.y));
      Val(nome, tipo, "Z", Num(t->m_d.m_vPosition.z));
      Val(nome, tipo, "RotZ", Num(t->m_d.m_rotZ));
      Val(nome, tipo, "Caduta", Num(t->GetAnimOffset())); // engine: drop or hit movement
      break;
   }
   case eItemTrigger:
   {
      Trigger* const tr = static_cast<Trigger*>(p);
      Val(nome, tipo, "Visible", Bsi(tr->m_d.m_visible));
      Val(nome, tipo, "Image", tr->m_d.m_szImage);
      Val(nome, tipo, "Radius", Num(tr->m_d.m_radius));
      Val(nome, tipo, "Rotation", Num(tr->m_d.m_rotation));
      Val(nome, tipo, "Enabled", Bsi(tr->m_d.m_enabled));
      Val(nome, tipo, "Affondo", Num(tr->GetAnimOffset())); // engine: sink of the hit
      break;
   }
   case eItemSpinner:
   {
      Spinner* const sp = static_cast<Spinner*>(p);
      Val(nome, tipo, "Visible", Bsi(sp->m_d.m_visible));
      Val(nome, tipo, "Image", sp->m_d.m_szImage);
      if (const HitSpinner* const hs = sp->GetHitSpinner())
         Val(nome, tipo, "Angolo", Num(hs->m_spinnerMover.m_angle)); // engine
      break;
   }
   case eItemGate:
   {
      Gate* const g = static_cast<Gate*>(p);
      Val(nome, tipo, "Visible", Bsi(g->m_d.m_visible));
      Val(nome, tipo, "Image", g->m_d.m_szImage);
      if (const HitGate* const hg = g->GetHitGate())
         Val(nome, tipo, "Angolo", Num(hg->m_gateMover.m_angle)); // engine
      break;
   }
   case eItemFlipper:
   {
      Flipper* const fl = static_cast<Flipper*>(p);
      Val(nome, tipo, "Visible", Bsi(fl->m_d.m_visible));
      Val(nome, tipo, "Image", fl->m_d.m_szImage);
      Val(nome, tipo, "Color", NumI((int)fl->m_d.m_color));
      if (const HitFlipper* const hf = fl->GetHitFlipper())
         Val(nome, tipo, "Angolo", Num(hf->m_flipperMover.m_angleCur)); // engine
      break;
   }
   case eItemPlunger:
   {
      Plunger* const pl = static_cast<Plunger*>(p);
      Val(nome, tipo, "Visible", Bsi(pl->m_d.m_visible));
      Val(nome, tipo, "Image", pl->m_d.m_szImage);
      if (const HitPlunger* const hp = pl->GetHitPlunger())
         Val(nome, tipo, "Posizione", Num(hp->m_plungerMover.m_pos)); // engine
      break;
   }
   case eItemKicker:
   {
      Kicker* const k = static_cast<Kicker*>(p);
      Val(nome, tipo, "Visible", Bsi(k->m_d.m_visible));
      Val(nome, tipo, "Image", k->m_d.m_szImage);
      Val(nome, tipo, "Enabled", Bsi(k->m_d.m_enabled));
      break;
   }
   case eItemRubber:
   {
      Rubber* const rb = static_cast<Rubber*>(p);
      Val(nome, tipo, "Visible", Bsi(rb->m_d.m_visible));
      Val(nome, tipo, "Image", rb->m_d.m_szImage);
      Val(nome, tipo, "RotX", Num(rb->m_d.m_rotX));
      Val(nome, tipo, "RotY", Num(rb->m_d.m_rotY));
      Val(nome, tipo, "RotZ", Num(rb->m_d.m_rotZ));
      Val(nome, tipo, "Height", Num(rb->m_d.m_height));
      break;
   }
   case eItemDecal:
   {
      Decal* const d = static_cast<Decal*>(p);
      Val(nome, tipo, "Visible", Bsi(d->m_d.m_visible));
      Val(nome, tipo, "Image", d->m_d.m_szImage);
      Val(nome, tipo, "Color", NumI((int)d->m_d.m_color));
      Val(nome, tipo, "Text", d->m_d.m_text);
      break;
   }
   case eItemTextbox:
   {
      Textbox* const tb = static_cast<Textbox*>(p);
      Val(nome, tipo, "Visible", Bsi(tb->m_d.m_visible));
      Val(nome, tipo, "Text", tb->m_d.m_text);
      Val(nome, tipo, "FontColor", NumI((int)tb->m_d.m_fontcolor));
      Val(nome, tipo, "BackColor", NumI((int)tb->m_d.m_backcolor));
      break;
   }
   default:
      break;
   }
}

static void LeggiPallina(Ball* const b, const string& nome)
{
   const char* const tipo = "palla";
   Val(nome, tipo, "X", Num(b->GetPosition().x));
   Val(nome, tipo, "Y", Num(b->GetPosition().y));
   Val(nome, tipo, "Z", Num(b->GetPosition().z));
   Val(nome, tipo, "Color", NumI((int)b->m_d.m_color));
   Val(nome, tipo, "Image", b->m_d.m_imageDecal);
   Val(nome, tipo, "DecalMode", Bsi(b->m_d.m_decalMode));
}

// ---------------------------------------------------------------------------------------------------------------------
// Route B: the properties the script assigns, read through IDispatch exactly as the script would

struct Coppia
{
   IEditable* part;
   string prop;
};
static std::vector<Coppia> s_coppie;
static std::vector<string> s_coppieTavolo; // R20A: route C, appearance properties of the table object itself
static bool s_coppieLette = false;

static IDispatch* Disp(IEditable* const p) { return p && p->GetIScriptable() ? p->GetIScriptable()->GetIDispatch() : nullptr; }

static void CostruisciCoppie()
{
   s_coppieLette = true;
   PinTable* const t = g_pplayer && g_pplayer->m_ptable ? g_pplayer->m_ptable : nullptr;
   if (!t)
      return;
   string src = t->m_script_text;
   if (src.empty())
      return;
   std::transform(src.begin(), src.end(), src.begin(), [](unsigned char c) { return (char)std::tolower(c); });
   auto isWord = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
   std::map<string, std::set<string>> props; // part name -> properties written
   std::vector<std::pair<string, string>> loops;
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
      std::vector<string> parts;
      {
         string cur;
         inText = false;
         for (const char c : line)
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
            std::istringstream is(st.substr(9));
            string var, in, coll;
            is >> var >> in >> coll;
            if (in == "in" && !var.empty() && !coll.empty())
               loops.push_back({ var, coll });
            continue;
         }
         if ((st == "next" || st.rfind("next ", 0) == 0 || st.rfind("next\r", 0) == 0) && !loops.empty())
         {
            loops.pop_back();
            continue;
         }
         // NAME.PROPERTY = (spaces around the dot allowed); «me.» and «a.b.» are skipped
         for (size_t d = st.find('.'); d != string::npos; d = st.find('.', d + 1))
         {
            size_t b = d;
            while (b > 0 && (st[b - 1] == ' ' || st[b - 1] == '\t'))
               b--;
            size_t w = b;
            while (w > 0 && isWord(st[w - 1]))
               w--;
            if (w == b || (w > 0 && st[w - 1] == '.'))
               continue; // no name, or a member of something else
            const string name = st.substr(w, b - w);
            if (name == "me" || name == "controller")
               continue;
            size_t e = d + 1;
            if (e >= st.size() || !isWord(st[e]))
               continue;
            size_t f = e;
            while (f < st.size() && isWord(st[f]))
               f++;
            const string prop = st.substr(e, f - e);
            while (f < st.size() && (st[f] == ' ' || st[f] == '\t'))
               f++;
            if (f >= st.size() || st[f] != '=' || (f + 1 < st.size() && st[f + 1] == '='))
               continue;
            if (prop == "visible" || prop == "image" || prop == "imagea")
            {
               // already read by route A on every part: no need for the dispatch route
            }
            bool viaLoop = false;
            for (const auto& [var, coll] : loops)
               if (var == name)
               {
                  props["@" + coll].insert(prop);
                  viaLoop = true;
               }
            if (!viaLoop)
               props[name].insert(prop);
         }
      }
   }
   std::map<IEditable*, std::set<string>> byPart;
   for (IEditable* const part : t->GetParts())
      if (const auto it = props.find(string(part->GetName())); it != props.end())
         byPart[part].insert(it->second.begin(), it->second.end());
   // the script is lower case: the part names are not, so compare lower case
   for (IEditable* const part : t->GetParts())
   {
      string nm = part->GetName();
      std::transform(nm.begin(), nm.end(), nm.begin(), [](unsigned char c) { return (char)std::tolower(c); });
      if (const auto it = props.find(nm); it != props.end())
         byPart[part].insert(it->second.begin(), it->second.end());
   }
   for (auto* const coll : t->GetCollections())
      if (const auto it = props.find("@" + string(static_cast<IScriptable*>(coll)->get_Name())); it != props.end())
         for (IEditable* const part : coll->GetParts())
            byPart[part].insert(it->second.begin(), it->second.end());
   for (const auto& [part, pr] : byPart)
      for (const string& x : pr)
         s_coppie.push_back({ part, x });

   // R20A (route C): the TABLE object itself. Part of what the script changes is not on a part but on the table
   // (the ball image/decals/bulb scale hook of MIB writes table1.BallImage, table1.BallFrontDecal, table1.BallDecalMode,
   // table1.DefaultBulbIntensityScale). Route A reads parts only and route B keeps parts only, so those changes were
   // invisible to the registry. Every name the script assigns that is NOT a part is tried on the table's own script
   // interface: if the property exists there, it is a table property. Only the APPEARANCE properties are kept (ball
   // image/decals/reflections/trail, bulb intensity, bloom): score, credits, BallsOnPlayfield and the other counters are
   // not visual states and would flood the coverage with numbers that no bake can use.
   {
      static const char* const APPEARENZA[] = { "BallImage", "BallFrontDecal", "BallDecalMode", "DefaultBulbIntensityScale",
         "BallReflection", "BallTrail", "BallPlayfieldReflectionScale", "PlayfieldReflectionStrength", "BloomStrength",
         "EnableDecals", "BallBrightness", "BallSize" };
      std::set<string> nomiPezzi;
      for (IEditable* const part : t->GetParts())
      {
         string nm = part->GetName();
         std::transform(nm.begin(), nm.end(), nm.begin(), [](unsigned char c) { return (char)std::tolower(c); });
         nomiPezzi.insert(nm);
      }
      IEditable* const tavolo = t;
      IDispatch* const dt = Disp(tavolo);
      for (const auto& [nome, pr] : props)
      {
         if (!nome.empty() && nome[0] == '@')
            continue; // a collection: already expanded part by part
         if (nomiPezzi.count(nome))
            continue; // a part: routes A and B already cover it
         for (const char* const prop : APPEARENZA)
         {
            string minuscolo(prop);
            std::transform(minuscolo.begin(), minuscolo.end(), minuscolo.begin(), [](unsigned char c) { return (char)std::tolower(c); });
            if (!pr.count(minuscolo))
               continue;
            std::wstring w;
            for (const char* c = prop; *c; c++)
               w += (wchar_t)*c;
            LPOLESTR nn = const_cast<LPOLESTR>(w.c_str());
            DISPID id;
            if (dt && SUCCEEDED(dt->GetIDsOfNames(IID_NULL, &nn, 1, 0, &id))
               && std::find(s_coppieTavolo.begin(), s_coppieTavolo.end(), string(prop)) == s_coppieTavolo.end())
               s_coppieTavolo.push_back(prop);
         }
      }
   }
   PLOGI << "RegistroGioco: " << s_coppie.size() << " properties written by the script, read through the script interface";
   PLOGI << "R20A: " << s_coppieTavolo.size() << " appearance properties of the table assigned by the script:";
   for (const string& p : s_coppieTavolo)
      PLOGI << "R20A: table property recorded: " << p;
}

static bool LeggiProp(IEditable* const p, const string& prop, string& out)
{
   IDispatch* const d = Disp(p);
   if (!d)
      return false;
   std::wstring w(prop.begin(), prop.end());
   LPOLESTR n = const_cast<LPOLESTR>(w.c_str());
   DISPID id;
   if (FAILED(d->GetIDsOfNames(IID_NULL, &n, 1, 0, &id)))
      return false;
   DISPPARAMS none = { nullptr, nullptr, 0, 0 };
   VARIANT v;
   VariantInit(&v);
   if (FAILED(d->Invoke(id, IID_NULL, 0, DISPATCH_PROPERTYGET, &none, &v, nullptr, nullptr)))
      return false;
   bool ok = true;
   switch (V_VT(&v))
   {
   case VT_BOOL: out = Bsi(V_BOOL(&v) != VARIANT_FALSE); break;
   case VT_R4: out = Num(V_R4(&v)); break;
   case VT_R8: out = Num((float)V_R8(&v)); break;
   case VT_I4: out = NumI(V_I4(&v)); break;
   case VT_I2: out = NumI((int)V_I2(&v)); break;
   case VT_BSTR:
   {
      const std::wstring s(V_BSTR(&v) ? V_BSTR(&v) : L"");
      out.assign(s.begin(), s.end());
      break;
   }
   default: ok = false; break;
   }
   VariantClear(&v);
   return ok;
}

static void LeggiScript()
{
   if (!s_coppieLette)
      CostruisciCoppie();
   for (const Coppia& c : s_coppie)
   {
      string v;
      if (!LeggiProp(c.part, c.prop, v))
         continue;
      string nome = c.part->GetName();
      if (nome.empty())
         continue;
      Val(nome, TipoNome(c.part->GetItemType()), ("Script." + c.prop).c_str(), v);
   }
}

// R20A (route C): the appearance properties of the TABLE, read on the table's own script interface, the same the
// script uses. Recorded under the name "tavolo" so the bake can see them without any table name in the code.
static void LeggiTavolo()
{
   if (!s_coppieLette)
      CostruisciCoppie();
   if (!g_pplayer || !g_pplayer->m_ptable)
      return;
   // R20D (07/12/2026): the appearance of the BALL as ONE value "image|decalmode|decal". In VPX the ball takes image, decal
   // mode and decal image of the TABLE when it is created (Ball::RenderSetup -> ResolveImages), so the bake must know which
   // COMBINATIONS really existed: the script changes them between one ball and the next, and a combination whose image is
   // empty is a DARK ball, not a missing one. Distinct values, written like the «Colori» pairs of the lights.
   {
      const PinTable* const tb = g_pplayer->m_ptable;
      Val("tavolo", "tavolo", "Palla", tb->m_ballImage + "|" + (tb->m_BallDecalMode ? "1" : "0") + "|" + tb->m_ballImageDecal);
   }
   if (s_coppieTavolo.empty())
      return;
   IEditable* const t = g_pplayer->m_ptable;
   for (const string& prop : s_coppieTavolo)
   {
      string v;
      if (!LeggiProp(t, prop, v))
         continue;
      Val("tavolo", "tavolo", prop.c_str(), v);
   }
}

// ---------------------------------------------------------------------------------------------------------------------
// R20A: EXPLORER instead of the fixed 41 s scenario (attract, coin + start, one hit every 250 ms per part, flippers
// pressed twice). The old scenario never launched the ball — it stayed in the plunger lane — so bumpers, targets,
// missions and the visual changes the script makes were never seen. The explorer is the same for every table and uses
// only the table itself:
//  - several games in a row: when no ball is on the table for 2 s the coin and the start key are sent again (the same
//    KeyDown/KeyUp the input manager sends), never a tilt;
//  - the ball is really launched with the launch-ball action (the table script pulls and fires the plunger) and kept in
//    play by automatic flippers: a flipper is pressed when a ball is over it, using the flipper's own geometry (pivot,
//    length, park angle), so it works for any table and any number of flippers;
//  - the hit objects with events are fired in a RANDOM order (fixed seed, written in the registry) and repeated several
//    times, because the scripts count the hits (targets dropped, laps, sequences); triggers get their UnHit too (a
//    trigger script usually resets its state there) and kickers/holes are in the same list (they are hit objects with
//    events), so the deep script paths (missions, ball changes) are reached;
//  - the exploration ends when no NEW visual state appeared for QUIETE seconds of game time, or at the MAX cap.

static std::vector<HitObject*> s_colpi;
static bool s_colpiLette = false;
static size_t s_colpo = 0;
static int s_giro = 0; // how many times the shuffled hit list has been played
static uint32_t s_prossimoColpo = 0;
static std::mt19937 s_rng;
static uint32_t s_seme = 1;
static int s_ripetizioni = 4;
static uint32_t s_quieteMs = 120000;
static uint32_t s_maxMs = 900000;
static uint32_t s_miratoOgniMs = 5000; // R20B (C): one targeted hit every this many seconds
static uint32_t s_coperturaOgniMs = 10000;
static uint32_t s_successivoLancio = 0;
static uint32_t s_rilascioLancio = 0;
static bool s_lancioInCorso = false;
static uint32_t s_inizioLancio = 0;       // R20B (6): when the spring started to be pulled
static float s_ultimaPosPlunger = 1e9f;   // R20B (6): last position of the rod, to see when it is fully retracted
static int s_posStabile = 0;              // R20B (6): frames the rod has not moved
static uint32_t s_ultimaPallina = 0;
static uint32_t s_ultimoMovimento = 0; // R20B (5): last game time a ball was really moving (speed^2 > 1)
static uint32_t s_ultimoLancio = 0;    // R20B (5): last launch action sent by the explorer
static uint32_t s_ultimoAvvio = 0;
static int s_partite = 0;
static bool s_flipperGiu[2] = { false, false };
static bool s_fine = false;
static std::chrono::steady_clock::time_point s_inizioReale;
static double s_secondiReali = 0.0;

static void Tasto(const unsigned int azione, const bool giu)
{
   if (!g_pplayer || !g_pplayer->m_ptable)
      return;
   CComVariant rgvar[1] = { CComVariant((int)(0x10000 | azione)) };
   DISPPARAMS dp = { rgvar, nullptr, 1, 0 };
   g_pplayer->m_ptable->FireDispID(giu ? DISPID_GameEvents_KeyDown : DISPID_GameEvents_KeyUp, &dp);
}

static uint32_t NumeroDa(const char* const nome, const uint32_t predefinito)
{
   const char* const v = std::getenv(nome);
   if (!v || !*v)
      return predefinito;
   const long n = strtol(v, nullptr, 10);
   return n > 0 ? (uint32_t)n : predefinito;
}

static void InitEsploratore()
{
   static bool fatto = false;
   if (fatto)
      return;
   fatto = true;
   s_seme = NumeroDa("VPX_EXPORT2D_REGISTRA_SEME", 1);
   s_ripetizioni = (int)NumeroDa("VPX_EXPORT2D_REGISTRA_RIPETIZIONI", 4);
   s_quieteMs = NumeroDa("VPX_EXPORT2D_REGISTRA_QUIETE", 120) * 1000u;
   s_maxMs = NumeroDa("VPX_EXPORT2D_REGISTRA_MAX", 900) * 1000u;
   s_coperturaOgniMs = NumeroDa("VPX_EXPORT2D_REGISTRA_COPERTURA_OGNI", 10) * 1000u;
   s_miratoOgniMs = NumeroDa("VPX_EXPORT2D_REGISTRA_MIRATO", 5) * 1000u; // R20B (C)
   s_rng.seed(s_seme);
   s_inizioReale = std::chrono::steady_clock::now();
   PLOGI << "R20A: explorer, seed " << s_seme << ", repetitions " << s_ripetizioni << ", quiet " << s_quieteMs / 1000u
         << " s of game, cap " << s_maxMs / 1000u << " s of game, coverage every " << s_coperturaOgniMs / 1000u << " s";
}

static void CostruisciColpi()
{
   s_colpiLette = true;
   if (!g_pplayer || !g_pplayer->m_ptable)
      return;
   // ONE hit object per part: a rubber or a trigger is made of many segments, all with the same event, and firing every
   // segment would neither add information nor let the exploration finish.
   // R20A: the old filter required HitObject::m_fe (the "fire events" flag of the collision shapes) and that excluded the
   // KICKERS and the HOLES, whose hit circle fires its event through its own physics path (m_fe false, m_obj set): the
   // deep script paths that start from a kicker hit (multiball, ball changes) were never reached. Any hit object with an
   // event target (m_obj) is used now.
   for (IEditable* const p : g_pplayer->m_ptable->GetParts())
      if (IHitable* const h = p->GetIHitable())
         for (HitObject* const ho : h->GetHitObjects(false))
            if (ho && ho->m_obj)
            {
               s_colpi.push_back(ho);
               break;
            }
   PLOGI << "RegistroGioco: " << s_colpi.size() << " hit objects with events (explorer)";
}

// R20A: the order is random but repeatable: the seed is fixed by VPX_EXPORT2D_REGISTRA_SEME and written in the registry,
// so the same registry can be replayed and compared with another run.
static void Mescola()
{
   if (s_colpi.empty())
      return;
   std::shuffle(s_colpi.begin(), s_colpi.end(), s_rng);
   PLOGI << "R20A: hit list shuffled (" << s_colpi.size() << " objects), pass " << (s_giro + 1) << "/" << s_ripetizioni;
}

// R20A: REAL hits. A fake Hit event runs the script out of context and many scripts read ActiveBall inside their hit
// handlers: on MIB a run with fake hits produced 7299 "Runtime error on line 1109 ... E_POINTER", and a hit without a
// ball is not a hit at all (missions do not advance, the bumper does not animate with the physics). The explorer now
// DROPS A REAL BALL onto the object: the ball falls from above the object's own hit box, the physics raises the event
// with a valid ActiveBall and the bumper ring/skirt animation comes from the physics, as in a real game. Position comes
// from the object's hit box (or its center); radius and mass from a real ball of the table.
// R20A: the probe balls are recognised by their NAME, not by their pointer: the engine frees and reuses the memory of a
// destroyed ball, so a saved pointer can become another ball of the table (double destroy / heap corruption: a run
// crashed with "free(): invalid next size"). The name is what the registry uses to skip them.
static bool s_colpoAttivo = false;
static uint32_t s_colpoScadenza = 0;
static int s_colpiSaltati = 0;      // no free ball on the table to move (the game is not running or every ball is locked)
static int s_colpiNonColpibili = 0; // objects with no usable hit box (counted, never faked)
static int s_porteOccupate = 0;     // R20B: kicker/hole that already holds a ball, so its event path is blocked for now
// R20B (1+2): what the explorer did, to check afterwards whether the event really started and whether the ball the
// explorer moved has been captured by a kicker that the script does not release.
static Ball* s_pallaColpita = nullptr;
static KickerHitCircle* s_kickerColpito = nullptr;
static uint32_t s_istanteCattura = 0;
static int s_sblocchi = 0;                           // times a captured ball was released with the kicker's own Kick
static int s_cicli = 0;                              // R20C (2): loops created by the explorer and broken (same kicker twice)
static int s_portePartite = 0;                       // targeted hits after which the function really ran
static int s_miratoFunc = -1;                        // index of the function the current targeted hit is for
static uint32_t s_fineColpo = 0;
static std::map<IEditable*, int> s_tentativi;        // attempts per port: the side is swapped at every attempt
// R20C (1, correction): the precedence of an open kicker must last a few hits only. Every port part is observed at every
// targeted hit: when the script switches it from closed to open the counter restarts, and the precedence lasts until it
// has had 3 attempts since then. Without this the open kickers won for ever (PyramidKicker 11, Drain 11, lock 10).
static std::map<IEditable*, bool> s_portaAperta;       // last state seen of every port part
static std::map<IEditable*, int> s_tentDaRiaccensione;  // attempts since the script opened that port again
// R20C (2): the safety net against a loop the EXPLORER creates: where the ball was before the targeted hit (so it can be
// put back there) and when every kicker took the ball the explorer moved (twice within 10 s of game = a loop).
static vec3 s_posPrimaDelColpo = vec3(0.f, 0.f, 0.f);
static std::map<KickerHitCircle*, uint32_t> s_catturaDi;
// R20C (5): ports where the explorer itself created the loop: they are «tried without result» FOR GOOD. A flag, not
// «tentativi = 3»: lowering the counter put the port back into the rotation and the loop went on (lavoro5: port 'lock'
// hit 16 times, because the safety net reset it to 3 every time).
static std::map<IEditable*, bool> s_porteEsito;
// R20C (2): the CATCH-ALL balls the table keeps for itself (a captive ball never moves from where the table put it): they
// are not balls in play and must not be counted as «no free ball».
static std::map<Ball*, std::pair<vec3, bool>> s_pallaFerma; // ball -> first position, never moved
static int s_captive = 0;
static std::map<IEditable*, int> s_porteMaiPartite;  // hits that never raised the event (counted per port)
static std::vector<KickerHitCircle*> s_kickerSfere;  // R20B (4): every kicker/hole collider of the table
static std::map<KickerHitCircle*, std::pair<HitBall*, uint32_t>> s_catturate; // held ball -> first frame it was seen
static int s_pallineServite = 0;                     // R20B (4): times the explorer had no free ball (launch/coin+start)
// R20C (C): WHY the explorer had no free ball, one counter per reason (measured, never guessed).
static int s_senzaPallinaNessuna = 0;  // no ball object on the table at all
static int s_senzaPallinaKicker = 0;   // every ball is held by a kicker or a hole (never freed by the explorer)
static int s_senzaPallinaCorsia = 0;   // the only balls are inside the launch lane (the spring is their way out)
static int s_senzaPallinaFerme = 0;    // balls on the playfield, all still, and a game is running
static int s_atteseGettone = 0;        // times the coin + start went out because the table was idle
static uint32_t s_corsiaDa = 0;        // R20C (C): game time a ball has been in the launch lane (0 = lane empty)

// R21F: THE TABLE DOES NOT ALWAYS IGNORE THE START KEY BECAUSE IT WANTS A CREDIT. Many tables give every key to a screen
// of their own between two games: the classic one is the high-score NAME ENTRY. The scripts of four tables read here
// (Pokemon Dungeon, Men In Black, One Piece, The Mandalorian) share the same code: Table1_KeyDown does
// `If hsbModeActive Then EnterHighScoreKey(keycode)`, and that routine answers ONLY to LeftFlipperKey and RightFlipperKey
// (previous/next letter) and to PlungerKey OR StartGameKey (confirm the letter); the third confirm calls
// HighScoreCommitName, which clears hsbModeActive and calls EndOfBallComplete. The block that starts a game sits inside
// `If bGameInPlay AND NOT Tilted`, so on that screen the credit is COUNTED and the start key is EATEN: the ball never
// comes back and a coin + start loop goes on for ever (R21D: 101 coins, 0 balls, coverage frozen at 205/608).
// The explorer therefore behaves as a player: when a coin + start on an EMPTY table gives no ball within 5 s, the next
// round sends a short KEY REVIEW — start, launch, right flipper, each pressed and released, one key every ~300 ms, at
// most 12 keys, spread over the frames — and then goes back to the coin + start. On those four scripts three confirms
// close the entry, so the review leaves the screen; on any table the keys are the ordinary ones a player has, nothing is
// written in the table and no table name or field is read here.
static int s_rassegne = 0;             // R21F: key reviews sent (a counter in registro_gioco.json)
static uint32_t s_ultimoGettone = 0;   // R21F: game time of the last coin + start sent with NO ball in play (0 = none to check)
static int s_rassegnaTasto = -1;       // R21F: -1 = no review running, else the index of the next key to send
static bool s_rassegnaGiu = false;     // R21F: the key of the review is down right now
static uint32_t s_rassegnaQuando = 0;  // R21F: game time of the next key event of the review
static const int s_rassegnaTastiMax = 12; // R21F: at most this many keys per review (the task allows 12)
static const uint32_t s_rassegnaTieniMs = 120; // R21F: how long a key of the review stays down
static const uint32_t s_rassegnaPausaMs = 300; // R21F: between one key of the review and the next

// R21F: the balls the TABLE gave to the game. A captive ball is part of the table (R20C), a ball locked in a kicker is
// out of play: neither of them is «a game started», and the review must not be stopped by them.
static int PallineLibere()
{
   if (!g_pplayer)
      return 0;
   return std::max(0, (int)g_pplayer->m_vball.size() - s_captive);
}

// R21F: ONE place that sends the coin and the start key (the same three blocks that did it by hand now call this), and the
// only place that remembers whether that coin + start has to be CHECKED 5 s later: it is checked only when the table had
// NO ball in play, because that is when a new game has to appear. During a game the start key is allowed to do nothing
// (MIB sends it while a ball is in play) and a review there would be a change of behaviour with no reason.
static void GettoneEVia()
{
   if (!g_pplayer || !g_pplayer->m_ptable)
      return;
   const unsigned int gettone = g_pplayer->m_pininput.GetAddCreditActionId(0);
   Tasto(gettone, true);
   Tasto(gettone, false);
   const unsigned int avvio = g_pplayer->m_pininput.GetStartActionId();
   Tasto(avvio, true);
   Tasto(avvio, false);
   s_ultimoGettone = (PallineLibere() == 0) ? s_adesso : 0;
}

// R21F: WHICH key of the review. Three keys, in the order a player tries them on a screen that eats the start key: confirm
// the letter (start), launch, change the letter (right flipper). The three actions are asked to the input manager, so on
// every table they are the keys the script itself calls StartGameKey, PlungerKey, RightFlipperKey.
static unsigned int AzioneRassegna(const int tasto, const char** const nome)
{
   switch (tasto % 3)
   {
   case 1:
      if (nome)
         *nome = "lancio";
      return g_pplayer->m_pininput.GetLaunchBallActionId();
   case 2:
      if (nome)
         *nome = "flipper destro";
      return g_pplayer->m_pininput.GetRightFlipperActionId();
   default:
      if (nome)
         *nome = "via";
      return g_pplayer->m_pininput.GetStartActionId();
   }
}

// R21F: called once per frame by Fotogramma, after the explorer has looked at the balls and before the coin + start blocks.
// Two jobs, in this order: 1) did the last coin + start give a ball? (5 s is the window the task asks for); 2) run the key
// review, ONE key event at a time, never two in the same frame. A ball that appears during the review stops it at once: the
// table has a game again and the keys are not needed.
// R21F (1): THE SPY. A VBScript statement given in VPX_REGISTRA_SPIA is executed inside the table script engine, so the
// RECORDER can print the state of the SCRIPT ITSELF (bGameInPlay, BallsOnPlayfield, hsbModeActive, Credits …) at the very
// moment a game does not restart. The table script is not touched: it is the same call the script debugger uses for a
// statement typed by hand (Player::EseguiProvaScript, player.cpp). TEST ONLY, empty = off, so no other table is affected.
// It runs at the start of every key review and at most once every 5 s of game while no ball is in play.
static ScriptInterpreter* s_interp = nullptr; // set by PreparaCopertura (the only place where the player hands it over)
static uint32_t s_spiaQuando = 0;
static int s_spie = 0;

static const string& Spia()
{
   static const string istruzione = []() {
      const char* const v = std::getenv("VPX_REGISTRA_SPIA");
      return (v && *v) ? string(v) : string();
   }();
   return istruzione;
}

static void SpiaEsegui(const char* const quando)
{
   const string& istruzione = Spia();
   if (istruzione.empty() || s_interp == nullptr || !g_pplayer)
      return;
   s_spie++;
   PLOGI << "R21F: spia " << s_spie << " (" << quando << ", " << s_adesso / 1000 << " s di gioco): " << istruzione;
   s_interp->Evaluate(istruzione, true); // the same call the debugger makes for one statement
   if (s_interp->HasError())
      PLOGE << "R21F: la spia " << s_spie << " ha dato errore (vedi le righe di errore qui sopra): " << istruzione;
}

static void RassegnaTasti()
{
   if (!g_pplayer)
      return;
   const int libere = PallineLibere();
   // R21F (1): the spy, while the table has no ball in play: one line every 5 s of game, plus one at the start of every
   // review (see below). Without VPX_REGISTRA_SPIA nothing happens at all.
   if (!Spia().empty() && libere == 0 && (int32_t)(s_adesso - s_spiaQuando) >= 0)
   {
      s_spiaQuando = s_adesso + 5000;
      SpiaEsegui("nessuna pallina in gioco");
   }
   if (s_ultimoGettone != 0)
   {
      if (libere > 0)
         s_ultimoGettone = 0; // the coin + start worked: a ball is in play, nothing to check any more
      else if ((int32_t)(s_adesso - s_ultimoGettone) >= 5000 && (int32_t)(s_adesso - s_ultimoMovimento) >= 5000)
      {
         // 5 s with no ball after a coin + start on an empty table: the table is NOT waiting for a credit. The review goes
         // out, and it is counted and written in the registry, so the log of a run says how many times it was needed.
         s_ultimoGettone = 0;
         s_rassegnaTasto = 0;
         s_rassegnaGiu = false;
         s_rassegnaQuando = s_adesso;
         s_rassegne++;
         PLOGI << "R21F: rassegna tasti (" << s_rassegne << ")";
         SpiaEsegui("inizio rassegna"); // R21F (1): the state of the script at the moment of the key review
      }
   }
   if (s_rassegnaTasto < 0)
      return;
   if (libere > 0)
   {
      // a ball appeared: the table is playing again, the review stops where it is (the pressed key is released first)
      if (s_rassegnaGiu)
      {
         const char* nome = "";
         Tasto(AzioneRassegna(s_rassegnaTasto, &nome), false);
         s_rassegnaGiu = false;
      }
      PLOGI << "R21F: rassegna tasti stopped at key " << s_rassegnaTasto << " of " << s_rassegnaTastiMax << ", a ball is in play";
      s_rassegnaTasto = -1;
      return;
   }
   if ((int32_t)(s_adesso - s_rassegnaQuando) < 0)
      return;
   const char* nome = "";
   const unsigned int azione = AzioneRassegna(s_rassegnaTasto, &nome);
   if (!s_rassegnaGiu)
   {
      Tasto(azione, true);
      s_rassegnaGiu = true;
      s_rassegnaQuando = s_adesso + s_rassegnaTieniMs;
   }
   else
   {
      Tasto(azione, false);
      s_rassegnaGiu = false;
      s_rassegnaTasto++;
      s_rassegnaQuando = s_adesso + s_rassegnaPausaMs;
      if (s_rassegnaTasto >= s_rassegnaTastiMax)
      {
         s_rassegnaTasto = -1;
         PLOGI << "R21F: rassegna tasti " << s_rassegne << " finished (" << s_rassegnaTastiMax << " keys), back to coin + start";
      }
   }
}

// R20B (D): KICKERS AND HOLES. The kicker event does NOT come from touching the hit cylinder: KickerHitCircle::DoCollide
// fires Hit only when the ball is ENTERING (a volume state flip) and its height is BELOW a grab line
//   grabHeight = (zlow + radius) * hitAccuracy  (profile != V10_9)   or   zlow + radius * hitAccuracy  (V10_9)
// with hitAccuracy <= 1 (Kicker::put_HitAccuracy saturates it). R20A put the ball at the MIDDLE of the vertical range,
// which is above that line, so the kicker took the bevel path (DoChangeBallVelocity) and its *_hit subroutine never
// ran: the Enabled changes recorded without any script call were exactly that. Now the ball center goes just above
// zlow, i.e. at the BOTTOM of the cylinder; a small offset from the axis is kept (the hit test refuses an exact center:
// bcdd <= 1e-6) together with a non zero velocity (the hit test refuses a = 0). Two more guards come from the same
// code: a ball locked in a kicker (lockedInKicker) can never raise another event, and a KickerHitCircle that still
// holds a ball (m_pHitBall) ignores every collision until the script kicks it, so it is counted as «porta occupata
// ora» and never faked. Nothing is created, nothing is destroyed: one existing ball is moved, as in R20A.
// R21F (1e): A TELEPORT LEAVES EVERY VOLUME IT WAS INSIDE. VPX raises the UnHit event only when the BALL crosses the
// border of a trigger volume (collideex.cpp: the ball is compared with the volume set of the trigger). SetPosition jumps
// the ball over that border and VPX never notices: the trigger stays «occupied» for ever and the flag the script set in
// its Hit never goes back (Pokemon: swPlungerRest leaves bBallInPlungerLane = True, so CreateMultiballTimer_Timer exits at
// every try, no new ball is ever created and the table stays at bGameInPlay=True with BallsOnPlayfield=0: a state no key
// can recover from). So before EVERY teleport the explorer does exactly what VPX does when a ball really leaves: it takes
// each Trigger out of the ball's own volume list and calls OnHit(false), i.e. the UnHit. The other objects of the list
// (kickers, holes) are NOT touched: their release belongs to the script (R20C releases them with their own Kick).
// Where the ball arrives, the Hit is given by VPX itself at the next physics step (collide.cpp), so nothing is faked here.
static int s_unhitTeletrasporto = 0; // how many triggers the teleports had to leave (a counter in registro_gioco.json)

static void LasciaVolumi(Ball* const b, const char* const perche)
{
   if (!b || !b->m_hitBall.m_d.m_vpVolObjs)
      return;
   std::vector<IFireEvents*>& vol = *b->m_hitBall.m_d.m_vpVolObjs;
   const int prima = (int)vol.size();
   int usciti = 0;
   for (size_t i = vol.size(); i-- > 0;)
   {
      Trigger* const t = dynamic_cast<Trigger*>(vol[i]);
      if (t == nullptr)
         continue; // a kicker or a hole: the script owns it, its release is never faked
      vol.erase(vol.begin() + i);
      t->OnHit(false); // the same call VPX makes when the ball really leaves the volume
      usciti++;
      PLOGI << "R21F: teleport leaves trigger '" << t->GetName() << "' (UnHit)";
   }
   if (prima > 0)
      PLOGI << "R21F: teleport (" << perche << "): " << usciti << " triggers left, " << prima << " objects were in the volumes";
   s_unhitTeletrasporto += usciti;
}

static void ColpisciConPalla(HitObject* const ho, const bool rovescio)
{
   if (!g_pplayer || !g_pplayer->m_ptable || !ho)
      return;
   const bool kicker = ho->m_ObjType == eKicker; // in this engine the holes are kickers too
   if (kicker)
   {
      KickerHitCircle* const kc = static_cast<KickerHitCircle*>(ho); // Kicker::PhysicSetup builds it as KickerHitCircle
      if (kc->m_pHitBall)
      {
         s_porteOccupate++;
         return;
      }
   }
   // a ball locked inside a kicker or a hole is out of the game: it must not be the one moved
   Ball* b = nullptr;
   for (size_t i = g_pplayer->m_vball.size(); i-- > 0;)
   {
      Ball* const c = g_pplayer->m_vball[i];
      if (c && !c->m_hitBall.m_d.m_lockedInKicker)
      {
         b = c;
         break;
      }
   }
   if (!b)
   {
      s_colpiSaltati++;
      return;
   }
   const FRect3D& bb = ho->m_hitBBox;
   float cx, cy, z;
   if (bb.left <= bb.right && bb.top <= bb.bottom)
   {
      cx = (bb.left + bb.right) * 0.5f;
      cy = (bb.top + bb.bottom) * 0.5f;
      z = bb.zhigh;
   }
   else if (ho->m_editable)
   {
      const Vertex2D c = ho->m_editable->GetCenter();
      cx = c.x;
      cy = c.y;
      z = 0.f;
   }
   else
   {
      s_colpiNonColpibili++;
      return;
   }
   if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(z))
   {
      s_colpiNonColpibili++;
      return;
   }
   const float raggio = b->m_hitBall.m_d.m_radius;
   vec3 pos = b->GetPosition();
   vec3 vel(0.f, 0.f, 0.f);
   if (kicker)
   {
      // R20B (D): bottom of the hit cylinder, below the kicker grab line, see the note above
      pos.x = cx + 2.f;
      pos.y = cy + 2.f;
      pos.z = (bb.zlow <= bb.zhigh) ? bb.zlow + std::max(0.05f, raggio * 0.05f) : z + raggio + 2.f;
      vel = vec3(90.f, 90.f, -20.f);
      // R20B (6): the numbers of the event, to see WHY a kicker does not raise *_hit (the line the director asked for)
      if (ho->m_editable)
      {
         const Kicker* const k = static_cast<const Kicker*>(ho->m_editable);
         const float grab = (bb.zlow + raggio) * k->m_d.m_hitAccuracy; // same formula as KickerHitCircle::DoCollide
         PLOGI << "R20B kicker '" << ho->m_editable->GetName() << "': z " << pos.z << " grabHeight " << grab << " hitEvent "
               << (pos.z < grab ? 1 : 0) << " | accuracy " << k->m_d.m_hitAccuracy << " hitHeight " << k->m_d.m_hit_height
               << " radius " << k->m_d.m_radius << " legacy " << (k->m_d.m_legacyMode ? 1 : 0) << " fallThrough "
               << (k->m_d.m_fallThrough ? 1 : 0) << " enabled " << (k->m_d.m_enabled ? 1 : 0) << " zlow " << bb.zlow
               << " zhigh " << bb.zhigh << " ball r " << raggio;
      }
   }
   else
   {
      // R20B (4): back to the «inside the box» placement that worked (message 2) for triggers, targets, switches,
      // kickers and holes, spinners and gates. The approach from OUTSIDE toward the centre is kept only for the BUMPERS
      // (a bumper is hit by a ball coming from outside) and for the SLINGSHOTS (the active side), by TYPE of part, never
      // by name.
      const ItemTypeEnum tipoPezzo = ho->m_editable ? ho->m_editable->GetItemType() : eItemBall;
      const bool bumper = tipoPezzo == eItemBumper;
      const bool slingshot = ho->GetType() == eLineSegSlingshot;
      if (tipoPezzo == eItemHitTarget)
      {
         // R20C (9): a target gives its event ONLY from its front face, and the front face is the one whose normal is
         // (0,1,0) rotated by the target's own RotZ (the hit plane of a drop target lies at y≈0 with the normal along y).
         // R20B/R20C put the ball at (cx+2, cy+2) with velocity (+90,+90,-20): in front of the face but moving AWAY from
         // it, which is why 3 hits on TargetM and 3 on TargetI never dropped them (porte_che_non_partono).
         const HitTarget* const t = static_cast<const HitTarget*>(ho->m_editable);
         const float a = t->m_d.m_rotZ * 0.017453292f;
         const float nx = -sinf(a), ny = cosf(a);  // front normal, toward the player
         const float spinta = std::fabs(t->m_d.m_threshold) + 120.f; // well above the hit threshold, with margin
         const float davanti = raggio + 2.f;       // just in front of the face: no other collider can be in between
         pos.x = cx + nx * davanti;
         pos.y = cy + ny * davanti;
         pos.z = (bb.zlow <= bb.zhigh) ? (bb.zlow + bb.zhigh) * 0.5f : z + raggio;
         vel = vec3(-nx * spinta, -ny * spinta, 0.f);
      }
      else if (bumper || slingshot)
      {
         float mx = cx, my = cy, estensione = 2.f;
         if (ho->GetType() == eCircle)
         {
            const HitCircle* const c = static_cast<const HitCircle*>(ho);
            mx = c->center.x;
            my = c->center.y;
            estensione = c->radius;
         }
         else if (bb.left <= bb.right && bb.top <= bb.bottom)
         {
            mx = (bb.left + bb.right) * 0.5f;
            my = (bb.top + bb.bottom) * 0.5f;
            estensione = 0.5f * sqrtf((bb.right - bb.left) * (bb.right - bb.left) + (bb.bottom - bb.top) * (bb.bottom - bb.top));
         }
         const vec3 attuale = b->GetPosition();
         float dx = attuale.x - mx, dy = attuale.y - my;
         const float len = sqrtf(dx * dx + dy * dy);
         if (len > 1e-3f)
         {
            dx /= len;
            dy /= len;
         }
         else
         {
            dx = 1.f;
            dy = 0.f;
         }
         if (rovescio)
         {
            dx = -dx;
            dy = -dy;
         }
         const float fuori = estensione + raggio * 1.2f + 2.f;
         pos.x = mx + dx * fuori;
         pos.y = my + dy * fuori;
         pos.z = (bb.zlow <= bb.zhigh) ? std::min(bb.zlow + raggio * 0.6f, bb.zhigh - 0.1f) : raggio;
         if (pos.z < raggio * 0.5f)
            pos.z = raggio * 0.5f; // never below the playfield
         vel = vec3(-dx * 140.f, -dy * 140.f, 0.f);
      }
      else
      {
         pos.x = cx + 2.f;
         pos.y = cy + 2.f;
         pos.z = (bb.zlow <= bb.zhigh) ? (bb.zlow + bb.zhigh) * 0.5f + raggio * 0.5f : z + raggio + 2.f;
         vel = vec3(90.f, 90.f, -20.f);
      }
   }
   s_posPrimaDelColpo = b->GetPosition(); // R20C (2): where the ball was, to put it back if the port loops
   LasciaVolumi(b, "colpo mirato"); // R21F (1e): whatever trigger holds this ball must get its UnHit before the jump
   b->SetPosition(pos);
   b->SetVelocity(vel);
   s_colpoAttivo = true;
   s_colpoScadenza = s_adesso + 250;
   s_pallaColpita = kicker ? b : nullptr; // R20B (4): only a kicker can hold a ball, so only then a release is pending
   s_kickerColpito = kicker ? static_cast<KickerHitCircle*>(ho) : nullptr;
   s_istanteCattura = s_adesso;
}

// R20A: is a ball over this flipper? Pure geometry from the flipper itself: pivot (m_Center), length (m_FlipperRadius),
// park angle (m_StartAngle, degrees). "lungo" 0 = pivot, 1 = tip. No table name, no part name, any number of flippers.
static bool PallinaSulFlipper(const Flipper* const fl, const float bx, const float by, const float bz)
{
   const float L = fl->m_d.m_FlipperRadius;
   if (L <= 0.f)
      return false;
   const float a = fl->m_d.m_StartAngle * 0.017453292f;
   const float ux = cosf(a), uy = sinf(a);
   const float rx = bx - fl->m_d.m_Center.x;
   const float ry = by - fl->m_d.m_Center.y;
   const float lungo = (rx * ux + ry * uy) / L;
   const float lato = ry * ux - rx * uy;
   const float tolleranza = std::max(35.f, L * 0.45f);
   return lungo > 0.15f && lungo < 1.15f && std::fabs(lato) < tolleranza && bz < L * 1.5f;
}

static void FlipperAutomatici()
{
   if (!g_pplayer || !g_pplayer->m_ptable)
      return;
   std::vector<Flipper*> flippers;
   float minX = 1e30f, maxX = -1e30f;
   for (IEditable* const p : g_pplayer->m_ptable->GetParts())
      if (p->GetItemType() == eItemFlipper)
      {
         Flipper* const fl = static_cast<Flipper*>(p);
         flippers.push_back(fl);
         minX = std::min(minX, fl->m_d.m_Center.x);
         maxX = std::max(maxX, fl->m_d.m_Center.x);
      }
   if (flippers.empty())
      return;
   // left/right by the side of the flipper pivot: works with two flippers as with upper ones
   const float mezzo = (minX + maxX) * 0.5f;
   bool vicino[2] = { false, false };
   for (Ball* const b : g_pplayer->m_vball)
   {
      if (!b)
         continue;
      const auto bp = b->GetPosition();
      for (Flipper* const fl : flippers)
         if (PallinaSulFlipper(fl, bp.x, bp.y, bp.z))
            vicino[fl->m_d.m_Center.x <= mezzo ? 0 : 1] = true;
   }
   const unsigned int azione[2] = { g_pplayer->m_pininput.GetLeftFlipperActionId(), g_pplayer->m_pininput.GetRightFlipperActionId() };
   for (int s = 0; s < 2; s++)
   {
      if (vicino[s] == s_flipperGiu[s])
         continue;
      s_flipperGiu[s] = vicino[s];
      Tasto(azione[s], vicino[s]);
      if (vicino[s])
         PLOGI << "R20A: ball over the " << (s ? "right" : "left") << " flipper, pressed";
   }
}

// ---------------------------------------------------------------------------------------------------------------------
// ---------------------------------------------------------------------------------------------------------------------
//
// The owner's requirement: «be CERTAIN that every part of the script was executed». The VBScript interpreter is a
// compiled library (libwinevbs) and is not touched. The method is a copy IN MEMORY of the script, made before it is
// compiled: on the SAME LINE as the header of every Sub / Function / Property Get|Let|Set (also Public/Private, also
// with a parameter list continued on the next line with «_») a call `: <oggetto>.Segna <n>` is inserted. Same line =
// the line numbers of the script errors do not change and the .vpx file is never modified.
// <oggetto> is a small IDispatch written by hand and registered as a script item with ScriptInterpreter::AddItem(): the
// engine then resolves it like any other table object, nothing in the interpreter changes.
// The list of functions (name, line) and the number of calls of each one go to registro_gioco.json under "script".

struct FunzioneScript
{
   string nome;                    // as written in the script
   string nomel;                   // lower case, for the call graph
   int riga = 0;                   // 1 based, first line of the header
   size_t fineIns = 0;             // where the call is inserted (end of the header), in the original text
   size_t inizio = 0, fineCorpo = 0; // range of the function (its header up to the next header) in the original text
   string corpo;                   // R20B (B): its body, lower case, to find who enables a timer and who calls whom
   // R20C (A): the same body without comments and string literals, and the same without blanks: «Pezzo.Enabled = 1»,
   // «pezzo.enabled=1» and «Pezzo . Enabled = True» all become «pezzo.enabled=1», and a line commented out in the script
   // never counts as an enabler (MIB keeps «'K1croco.Enabled = 1», which opens nothing).
   string corpoNudo;
   string corpoNetto;
   int tentativi = 0;              // R20C (B): targeted hits aimed at the entry port of this function
   string chiusura;                // R20C (A): last closed port of this function and who opens it (empty if it is open)
   int indice = 0;                 // 1..N, the number the injected call passes to Segna
   int chiamate = 0;               // how many times the script really entered it
   std::vector<int> chiamanti;     // indexes of the functions whose body names this one
   IEditable* portaPezzo = nullptr; // the part to hit, when the entry port is an event of a part
   string porta;                   // human readable entry port
   string motivo;                  // filled at the end: why it was not executed
};

static std::vector<FunzioneScript> s_funzioni;
static std::vector<uint32_t> s_chiamate; // R20B: calls counted by the script item, one per function
static string s_oggettoCopertura;        // R20B: name of the script item the injected calls use
static std::vector<std::pair<uint32_t, size_t>> s_curvaScript; // game ms -> executed functions

// R20B (A): whole word, case insensitive match at i; i is advanced only when the word matches.
static bool ParolaUguale(const string& s, size_t& i, const char* const w)
{
   const size_t n = strlen(w);
   size_t j = i;
   if (j + n > s.size())
      return false;
   for (size_t k = 0; k < n; k++)
      if (std::tolower((unsigned char)s[j + k]) != std::tolower((unsigned char)w[k]))
         return false;
   j += n;
   if (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_'))
      return false; // only a whole word: «SubSomething» is not «Sub»
   i = j;
   return true;
}

static void SaltaSpazi(const string& s, size_t& i)
{
   while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r'))
      i++;
}

// R20B (A): is there a procedure header starting at i? If so: fineIns = where the call goes, nome = the procedure.
static bool Intestazione(const string& s, const size_t pos, size_t& fineIns, string& nome)
{
   size_t j = pos;
   SaltaSpazi(s, j);
   size_t k = j;
   if (ParolaUguale(s, k, "public") || ParolaUguale(s, k, "private"))
   {
      j = k;
      SaltaSpazi(s, j);
      k = j;
   }
   if (ParolaUguale(s, k, "default")) // Public Default Property Get
   {
      j = k;
      SaltaSpazi(s, j);
      k = j;
   }
   if (ParolaUguale(s, k, "sub") || ParolaUguale(s, k, "function"))
      ;
   else if (ParolaUguale(s, k, "property"))
   {
      size_t m = k;
      SaltaSpazi(s, m);
      if (!(ParolaUguale(s, m, "get") || ParolaUguale(s, m, "let") || ParolaUguale(s, m, "set")))
         return false;
      k = m;
   }
   else
      return false;
   size_t m = k;
   SaltaSpazi(s, m);
   if (m >= s.size() || !(std::isalpha((unsigned char)s[m]) || s[m] == '_'))
      return false;
   const size_t inizioNome = m;
   while (m < s.size() && (std::isalnum((unsigned char)s[m]) || s[m] == '_'))
      m++;
   nome = s.substr(inizioNome, m - inizioNome);
   // end of the header: skip the «_» continuations, then the closing bracket of the parameter list, if any
   size_t e = m;
   for (;;)
   {
      SaltaSpazi(s, e);
      if (e + 1 < s.size() && s[e] == '_' && (s[e + 1] == '\n' || s[e + 1] == '\r'))
      {
         e++;
         while (e < s.size() && s[e] == '\r')
            e++;
         if (e < s.size() && s[e] == '\n')
            e++;
         continue;
      }
      break;
   }
   if (e < s.size() && s[e] == '(')
   {
      int livello = 0;
      while (e < s.size())
      {
         const char c = s[e];
         if (c == '(')
            livello++;
         else if (c == ')')
         {
            if (--livello == 0)
            {
               e++;
               break;
            }
         }
         e++;
      }
   }
   fineIns = e;
   return true;
}

// R20B (B): does «testo» (lower case) contain «parola» as a whole word?
static bool ContieneNome(const string& testo, const string& parola)
{
   if (parola.empty())
      return false;
   size_t p = testo.find(parola);
   while (p != string::npos)
   {
      const bool inizioOk = p == 0 || !(std::isalnum((unsigned char)testo[p - 1]) || testo[p - 1] == '_');
      const size_t d = p + parola.size();
      const bool fineOk = d >= testo.size() || !(std::isalnum((unsigned char)testo[d]) || testo[d] == '_');
      if (inizioOk && fineOk)
         return true;
      p = testo.find(parola, p + 1);
   }
   return false;
}

// R20C (A): the body of a function with comments (Rem, ' …) and string literals removed, so an assignment is only read
// where the script really runs it. A «Rem» or a «'» inside a string does not start a comment and a «"» inside a comment
// does not open a string: the two states are kept apart, statement by statement (the «:» separator).
static string SenzaCommenti(const string& s)
{
   string o;
   o.reserve(s.size());
   bool inTesto = false;
   bool inizioIstruzione = true;
   for (size_t i = 0; i < s.size(); i++)
   {
      const char c = s[i];
      if (inTesto)
      {
         if (c == '"')
         {
            inTesto = false;
            o += ' ';
         }
         else if (c == '\n')
         {
            inTesto = false; // an unterminated string cannot swallow the rest of the script
            o += '\n';
            inizioIstruzione = true;
         }
         continue;
      }
      if (c == '"')
      {
         inTesto = true;
         o += ' ';
         continue;
      }
      if (c == '\n')
      {
         o += '\n';
         inizioIstruzione = true;
         continue;
      }
      if (c == ':')
      {
         o += c;
         inizioIstruzione = true;
         continue;
      }
      if (c == '\'')
      {
         while (i + 1 < s.size() && s[i + 1] != '\n')
            i++;
         continue;
      }
      if (inizioIstruzione)
      {
         if (c == ' ' || c == '\t' || c == '\r')
         {
            o += ' ';
            continue;
         }
         if (i + 3 <= s.size() && std::tolower((unsigned char)s[i]) == 'r' && std::tolower((unsigned char)s[i + 1]) == 'e'
             && std::tolower((unsigned char)s[i + 2]) == 'm'
             && (i + 3 == s.size() || !(std::isalnum((unsigned char)s[i + 3]) || s[i + 3] == '_')))
         {
            while (i + 1 < s.size() && s[i + 1] != '\n')
               i++;
            continue;
         }
         inizioIstruzione = false;
      }
      o += c;
   }
   return o;
}

// R20B (A): read the ORIGINAL script text (strings and comments are respected, «Sub» inside a string or a comment is
// not a header) and fill the function list, the ranges and the call graph. No table name, no part name.
static void AnalizzaScript(const string& s)
{
   s_funzioni.clear();
   bool inTesto = false;
   bool inizioIstruzione = true;
   size_t i = 0;
   while (i < s.size())
   {
      const char c = s[i];
      if (c == '\n')
      {
         inizioIstruzione = true;
         inTesto = false;
         i++;
         continue;
      }
      if (c == '"')
      {
         inTesto = !inTesto; // a doubled "" inside a string toggles twice: the state is right anyway
         i++;
         continue;
      }
      if (!inTesto && c == '\'') // a comment goes to the end of the line
      {
         while (i < s.size() && s[i] != '\n')
            i++;
         continue;
      }
      if (!inTesto && c == ':')
      {
         inizioIstruzione = true;
         i++;
         continue;
      }
      if (!inTesto && inizioIstruzione)
      {
         if (c == ' ' || c == '\t' || c == '\r')
         {
            i++;
            continue;
         }
         size_t r = i;
         if (ParolaUguale(s, r, "rem")) // Rem comment
         {
            while (i < s.size() && s[i] != '\n')
               i++;
            continue;
         }
         size_t fineIns = 0;
         string nome;
         if (Intestazione(s, i, fineIns, nome))
         {
            FunzioneScript f;
            f.nome = nome;
            f.nomel = nome;
            std::transform(f.nomel.begin(), f.nomel.end(), f.nomel.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
            f.riga = 1 + (int)std::count(s.begin(), s.begin() + i, '\n');
            f.fineIns = fineIns;
            f.inizio = i;
            f.indice = (int)s_funzioni.size() + 1;
            s_funzioni.push_back(f);
            i = fineIns; // continue after the header (the rest of the line is scanned normally)
            inizioIstruzione = false;
            continue;
         }
         inizioIstruzione = false;
         i++;
         continue;
      }
      i++;
   }
   for (size_t k = 0; k < s_funzioni.size(); k++)
   {
      s_funzioni[k].fineCorpo = (k + 1 < s_funzioni.size()) ? s_funzioni[k + 1].inizio : s.size();
      s_funzioni[k].corpo = s.substr(s_funzioni[k].inizio, s_funzioni[k].fineCorpo - s_funzioni[k].inizio);
      std::transform(s_funzioni[k].corpo.begin(), s_funzioni[k].corpo.end(), s_funzioni[k].corpo.begin(),
                     [](unsigned char ch) { return (char)std::tolower(ch); });
   }
   // R20C (A): the readable copy of every body (comments and strings away) and the same without blanks, used to find WHO
   // writes <part>.Enabled = 1 however the assignment is spaced or split over the «:» statements.
   // R20C (1, correction): only spaces and tabs are dropped; a line end, a carriage return and a «:» become a SEPARATOR
   // ('\n'). Dropping them too glued the statements together («…ramp007.collidable=0kcroco.enabled=1») and the «0» before
   // the name made every match look like «xkroco.enabled», so no opener was ever found.
   for (FunzioneScript& f : s_funzioni)
   {
      f.corpoNudo = SenzaCommenti(f.corpo);
      f.corpoNetto.clear();
      f.corpoNetto.reserve(f.corpoNudo.size());
      for (const char c : f.corpoNudo)
      {
         if (c == ' ' || c == '\t')
            continue;
         if (c == '\n' || c == '\r' || c == ':')
            f.corpoNetto += '\n';
         else
            f.corpoNetto += c;
      }
   }
   // call graph: which other functions name this one inside their body
   for (size_t a = 0; a < s_funzioni.size(); a++)
   {
      for (size_t b = 0; b < s_funzioni.size(); b++)
         if (a != b && ContieneNome(s_funzioni[a].corpo, s_funzioni[b].nomel))
            s_funzioni[b].chiamanti.push_back((int)a);
   }
}

// R20B (A): the instrumented copy. Every insertion is `: <oggetto>.Segna <n>` at the end of the header, on the SAME
// line, so no line number changes (the error messages of the script keep pointing at the original lines).
static string StrumentaScript(const string& s, const string& oggetto)
{
   std::vector<std::pair<size_t, string>> ins;
   ins.reserve(s_funzioni.size());
   for (const FunzioneScript& f : s_funzioni)
      ins.push_back({ std::min(f.fineIns, s.size()), ": " + oggetto + ".Segna " + NumI(f.indice) });
   std::stable_sort(ins.begin(), ins.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
   string o;
   o.reserve(s.size() + ins.size() * 24);
   size_t p = 0;
   for (const auto& [pos, txt] : ins)
   {
      if (pos < p)
         continue; // two headers at the same place cannot happen, but never corrupt the text
      o.append(s, p, pos - p);
      o += txt;
      p = pos;
   }
   o.append(s, p, string::npos);
   return o;
}

// R20B (A): the script item the injected calls reach. Written by hand (no IDL, no generated proxy, nothing in
// libwinevbs): one method, «Segna n», that counts. Late bound exactly like the table objects: GetIDsOfNames + Invoke.
class ContatoreScript final : public IDispatch
{
public:
   ContatoreScript() = default;
   STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
   {
      if (!ppv)
         return E_POINTER;
      *ppv = nullptr;
      if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDispatch))
      {
         *ppv = static_cast<IDispatch*>(this);
         AddRef();
         return S_OK;
      }
      return E_NOINTERFACE;
   }
   STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)++m_ref; }
   STDMETHODIMP_(ULONG) Release() override
   {
      const ULONG l = (ULONG)--m_ref;
      if (l == 0)
         delete this;
      return l;
   }
   STDMETHODIMP GetTypeInfoCount(UINT* n) override
   {
      if (n)
         *n = 0; // no type information: the callers only use GetIDsOfNames/Invoke
      return S_OK;
   }
   STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo** t) override
   {
      if (t)
         *t = nullptr;
      return E_NOTIMPL;
   }
   STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR* nomi, UINT quanti, LCID, DISPID* ids) override
   {
      if (!nomi || !ids || quanti != 1)
         return E_INVALIDARG;
      if (wcsicmp(nomi[0], L"Segna") == 0)
      {
         ids[0] = 1;
         return S_OK;
      }
      return DISP_E_UNKNOWNNAME;
   }
   STDMETHODIMP Invoke(DISPID id, REFIID, LCID, WORD bandiere, DISPPARAMS* dp, VARIANT* risultato, EXCEPINFO*, UINT*) override
   {
      if (risultato)
         VariantInit(risultato);
      if (id != 1 || !(bandiere & DISPATCH_METHOD))
         return DISP_E_MEMBERNOTFOUND;
      if (!dp || dp->cArgs < 1 || !dp->rgvarg)
         return DISP_E_BADPARAMCOUNT;
      VARIANT v;
      VariantInit(&v);
      if (FAILED(VariantChangeType(&v, &dp->rgvarg[dp->cArgs - 1], 0, VT_I4)))
         return DISP_E_TYPEMISMATCH;
      const int n = V_I4(&v);
      VariantClear(&v);
      if (n >= 1 && n <= (int)s_chiamate.size())
         s_chiamate[(size_t)n - 1]++; // no lock: same thread as the frame callback that reads it
      return S_OK;
   }

private:
   LONG m_ref = 1;
};

// R20B (A): the item name must not collide with a part, a collection or the table itself (ScriptInterpreter::AddItem
// refuses a duplicate name and the injected calls would then reach the wrong object).
static string NomeLibero(PinTable* const t)
{
   std::set<string> usati;
   auto aggiungi = [&usati](const string& n) {
      string l = n;
      std::transform(l.begin(), l.end(), l.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
      usati.insert(l);
   };
   aggiungi(static_cast<IScriptable*>(t)->get_Name());
   for (IEditable* const p : t->GetParts())
      aggiungi(p->GetName());
   for (auto* const c : t->GetCollections())
      aggiungi(static_cast<IScriptable*>(c)->get_Name());
   string n = "CoperturaScript";
   int k = 0;
   for (;;)
   {
      string l = n;
      std::transform(l.begin(), l.end(), l.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
      if (usati.find(l) == usati.end())
         return n;
      n = "CoperturaScript_" + NumI(++k);
   }
}

// R20B (A): called by the player between ScriptInterpreter::Start() and Evaluate(): instruments the copy of the script
// that is about to be compiled and registers the counting item. With the recorder off (the normal game) it does nothing.
void PreparaCopertura(PinTable* const tavolo, ScriptInterpreter* const interp, string& script)
{
   s_interp = interp; // R21F (1): the spy needs the script engine, and this is where the player hands it over
   if (!Attivo() || !tavolo || !interp || script.empty() || !s_funzioni.empty())
      return;
   AnalizzaScript(script);
   if (s_funzioni.empty())
   {
      PLOGI << "R20B: no Sub/Function/Property found in the table script: coverage not instrumented";
      return;
   }
   s_chiamate.assign(s_funzioni.size(), 0);
   s_oggettoCopertura = NomeLibero(tavolo);
   ContatoreScript* const o = new ContatoreScript();
   interp->AddItem(std::wstring(s_oggettoCopertura.begin(), s_oggettoCopertura.end()), static_cast<IDispatch*>(o), false);
   o->Release(); // the interpreter keeps its own reference
   const size_t prima = script.size();
   script = StrumentaScript(script, s_oggettoCopertura);
   PLOGI << "R20B: script coverage armed: " << s_funzioni.size() << " Sub/Function/Property, calls injected as '"
         << s_oggettoCopertura << ".Segna <n>' on the header line (" << prima << " -> " << script.size() << " bytes)";
}

// R20B (A): the executed count, read from the counters the script item filled.
static size_t FunzioniEseguite()
{
   size_t n = 0;
   for (size_t i = 0; i < s_funzioni.size(); i++)
   {
      if (i < s_chiamate.size() && s_chiamate[i] > 0)
         s_funzioni[i].chiamate = (int)s_chiamate[i];
      if (s_funzioni[i].chiamate > 0)
         n++;
   }
   return n;
}

// R20B (F): end of the exploration when every REACHABLE function has been executed: reachable = it has at least one
// caller in the script or an entry port (event of a part, timer, key). A function with no caller and no port is dead
// code (it is listed by name in the registry and it never stops the run).
static bool TutteRaggiungibili()
{
   if (s_funzioni.empty())
      return false;
   for (const FunzioneScript& f : s_funzioni)
      if (f.chiamate == 0 && (!f.chiamanti.empty() || f.portaPezzo != nullptr || !f.porta.empty()))
         return false;
   return true;
}


// R20B (B): ENTRY PORTS of the functions that never ran, read from the script text (no table name, no part name):
//  - EVENT OF A PART: the name is <Pezzo>_<evento> (Pezzo_Hit, Pezzo_Timer, Pezzo_Spin, Pezzo_UnHit, Pezzo_Slingshot…
//    the event is whatever follows the underscore), where <Pezzo> is a part of the table (the longest name wins);
//  - TIMER kept disabled by the script: the port is the function that writes <Timer>.Enabled = True (the explorer NEVER
//    enables a timer itself: that would be a fake event), followed up to 4 levels;
//  - KEY: Table_KeyDown / Table_KeyUp;
//  - CALL: another function names it (the port is the caller's port, followed the same way);
//  - none of these: DEAD CODE, listed by name.
static std::map<IEditable*, HitObject*> s_portaPezzoColpo; // port part -> the hit object that raises its event
static uint32_t s_prossimoMirato = 0;
static int s_miratiFatti = 0;
static int s_miratiSenzaPorta = 0;
static bool s_porteLette = false;
static IEditable* s_ultimaPorta = nullptr;

static bool TimerAbilitato(IEditable* const t)
{
   string v;
   if (!LeggiProp(t, "enabled", v))
      return true; // cannot read it: do not skip the port
   return v != "0";
}

// R20C (A): the lower case copy of a name: the form every scan of the script uses.
static string Minuscolo(const string& s)
{
   string o = s;
   std::transform(o.begin(), o.end(), o.begin(), [](unsigned char c) { return (char)std::tolower(c); });
   return o;
}

// R20B (B) / R20C (A): which function of the script writes <Pezzo>.Enabled = 1 / True / -1, for ANY part (a kicker, a
// timer, a surface): it is the port that OPENS a closed port. The body is compared without blanks and without comments,
// so «Pezzo.Enabled = 1», «pezzo.enabled=1», «Pezzo . Enabled = True» all count, also when the assignment is one of the
// «:» statements of a line, while an assignment the script keeps commented out never does. SIZE_MAX = nobody enables it.
// R20C (4): the function that writes <part>.<prop> = on (on = 1 / true / -1) or, with acceso = false, the one that CLEARS
// it (0 / false). The same scan and the same cleaned text for every property: «Rsaveball.Collidable = 0» and
// «TargetM.IsDropped = 0» open a port exactly as «Kcroco.Enabled = 1» does. SIZE_MAX = nobody does it in the script.
static size_t ChiScrive(const string& nomeLower, const char* const prop, const bool acceso)
{
   if (nomeLower.empty())
      return SIZE_MAX;
   const string chiave = nomeLower + "." + prop + "=";
   for (size_t i = 0; i < s_funzioni.size(); i++)
   {
      const string& c = s_funzioni[i].corpoNetto;
      size_t p = c.find(chiave);
      while (p != string::npos)
      {
         // «xkroco.enabled=1» is not «kcroco.enabled=1» and «a.kcroco.enabled=1» is not either
         const bool inizioOk = p == 0 || !(std::isalnum((unsigned char)c[p - 1]) || c[p - 1] == '_' || c[p - 1] == '.');
         if (inizioOk)
         {
            const size_t e = p + chiave.size();
            const auto altroNome = [&c, e](const size_t n) {
               return e + n < c.size() && (std::isalnum((unsigned char)c[e + n]) || c[e + n] == '_');
            };
            const bool vero = (c.compare(e, 4, "true") == 0 && !altroNome(4))
               || (c.compare(e, 2, "-1") == 0 && !altroNome(2)) || (e < c.size() && c[e] == '1' && !altroNome(1));
            const bool falso = (c.compare(e, 5, "false") == 0 && !altroNome(5))
               || (e < c.size() && c[e] == '0' && !altroNome(1));
            if (acceso ? vero : falso)
               return i;
         }
         p = c.find(chiave, p + 1);
      }
   }
   return SIZE_MAX;
}

// R20C (4): who switches the port back ON: <part>.Enabled = 1 (a kicker, a timer).
static size_t ChiAbilitaPezzo(const string& nomeLower) { return ChiScrive(nomeLower, "enabled", true); }

// R20B (B): the same question for a timer, under the name the timer path of Classifica uses.
static size_t ChiAbilitaIlTimer(const string& nomeTimerLower) { return ChiAbilitaPezzo(nomeTimerLower); }

// R20C (1): the first part that the script itself can make collidable / not collidable and whose collision shape covers
// the point, while it IS collidable now: that is a port COVERED by a wall the script opens and closes (on MIB the ball
// saver kicker KsaveR is closed by the ramp Rsaveball, which the script sets «Rsaveball.Collidable = 0» only in
// Check10BankTargets). No part name and no table name: only the geometry and who the script writes.
static IEditable* PezzoCheCopre(const float x, const float y, IEditable* const escluso)
{
   if (!g_pplayer || !g_pplayer->m_ptable)
      return nullptr;
   static std::map<string, bool> s_scritto; // part name -> the script assigns its Collidable somewhere
   for (IEditable* const p : g_pplayer->m_ptable->GetParts())
   {
      if (!p || p == escluso)
         continue;
      const ItemTypeEnum tipo = p->GetItemType();
      if (tipo == eItemKicker || tipo == eItemTimer || tipo == eItemBall)
         continue;
      const string nm = Minuscolo(p->GetName());
      if (nm.empty())
         continue;
      auto it = s_scritto.find(nm);
      if (it == s_scritto.end())
      {
         const bool scritto = ChiScrive(nm, "collidable", true) != SIZE_MAX || ChiScrive(nm, "collidable", false) != SIZE_MAX;
         it = s_scritto.emplace(nm, scritto).first;
      }
      if (!it->second)
         continue; // the script never touches its Collidable: it is not a door
      IHitable* const h = p->GetIHitable();
      if (!h)
         continue;
      string v;
      const bool collidibile = LeggiProp(p, "collidable", v) ? (v != "0") : h->IsCollidable();
      if (!collidibile)
         continue;
      for (HitObject* const ho : h->GetHitObjects(false))
      {
         if (!ho)
            continue;
         const FRect3D& bb = ho->m_hitBBox;
         if (bb.left <= bb.right && bb.top <= bb.bottom && x >= bb.left && x <= bb.right && y >= bb.top && y <= bb.bottom)
            return p;
      }
   }
   return nullptr;
}

// R20C (1+3): a port the ball cannot open. A KICKER the script has disabled (KickerHitCircle::DoCollide returns at once),
// a TIMER the script has disabled (it never ticks), a DROP TARGET already dropped (it does not receive the hit) and a part
// COVERED by a collidable wall the script controls. Same rule for every table and every part.
static bool PortaChiusa(IEditable* const p)
{
   if (!p)
      return true;
   if (p->GetItemType() == eItemKicker)
      return !static_cast<const Kicker*>(p)->m_d.m_enabled;
   if (p->GetItemType() == eItemTimer)
      return !TimerAbilitato(p);
   if (p->GetItemType() == eItemHitTarget && static_cast<const HitTarget*>(p)->m_d.m_isDropped)
      return true;
   const Vertex2D c = p->GetCenter();
   return PezzoCheCopre(c.x, c.y, p) != nullptr;
}

// R20C (1+3): WHY the port is closed, in words, for the registry.
static string MotivoChiusura(IEditable* const p)
{
   if (!p)
      return "porta assente";
   if (p->GetItemType() == eItemKicker)
      return "kicker spento";
   if (p->GetItemType() == eItemTimer)
      return "timer spento";
   if (p->GetItemType() == eItemHitTarget && static_cast<const HitTarget*>(p)->m_d.m_isDropped)
      return "bersaglio abbattuto";
   const Vertex2D c = p->GetCenter();
   if (IEditable* const copre = PezzoCheCopre(c.x, c.y, p))
      return "coperta da " + copre->GetName();
   return "chiusa";
}

// R20C (1+3+4): who opens the port: <part>.Enabled = 1 for a kicker/timer, <part>.IsDropped = 0 for a dropped target,
// <cover>.Collidable = 0 for a covered one. SIZE_MAX = nobody in the script does it.
static size_t ChiApreLaPorta(IEditable* const p)
{
   if (!p)
      return SIZE_MAX;
   const string nm = Minuscolo(p->GetName());
   if (p->GetItemType() == eItemHitTarget)
   {
      const size_t e = ChiScrive(nm, "isdropped", false);
      if (e != SIZE_MAX)
         return e;
   }
   const Vertex2D c = p->GetCenter();
   if (IEditable* const copre = PezzoCheCopre(c.x, c.y, p))
   {
      const size_t e = ChiScrive(Minuscolo(copre->GetName()), "collidable", false);
      if (e != SIZE_MAX)
         return e;
   }
   return ChiAbilitaPezzo(nm);
}

// R21F (2): DOES THE EVENT OF THIS PART DESTROY THE BALL? Read from the script text, never from a part name: a Sub/Function
// whose port is this part and whose body (comments and strings already removed, lower case) contains «destroyball».
static bool PezzoDistruggePalla(IEditable* const p)
{
   if (!p)
      return false;
   for (const FunzioneScript& f : s_funzioni)
      if (f.portaPezzo == p && f.corpoNudo.find("destroyball") != string::npos)
         return true;
   return false;
}

static void Classifica()
{
   for (FunzioneScript& f : s_funzioni)
   {
      f.porta.clear();
      f.portaPezzo = nullptr;
      f.motivo.clear();
   }
   s_portaPezzoColpo.clear();
   s_kickerSfere.clear(); // R20B (4): all the kickers/holes, to release a ball that a script never releases
   for (HitObject* const ho : s_colpi)
      if (ho && ho->m_editable && s_portaPezzoColpo.find(ho->m_editable) == s_portaPezzoColpo.end())
         s_portaPezzoColpo[ho->m_editable] = ho;
   for (HitObject* const ho : s_colpi)
      if (ho && ho->m_ObjType == eKicker)
         s_kickerSfere.push_back(static_cast<KickerHitCircle*>(ho));
   std::vector<std::pair<string, IEditable*>> pezzi;
   for (const auto& [p, ho] : s_portaPezzoColpo)
   {
      string n = p->GetName();
      std::transform(n.begin(), n.end(), n.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
      if (!n.empty())
         pezzi.push_back({ n, p });
   }
   std::sort(pezzi.begin(), pezzi.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
   std::function<void(size_t, int)> risolvi;
   risolvi = [&](size_t i, int livello) {
      for (int giro = 0; giro < 5; giro++)
      {
         FunzioneScript& f = s_funzioni[i];
         if (livello > 4)
            return;
         if (f.porta.empty())
         {
            for (const auto& [n, p] : pezzi)
               if (f.nomel.size() > n.size() && f.nomel.compare(0, n.size(), n) == 0 && f.nomel[n.size()] == '_')
               {
                  f.portaPezzo = p;
                  f.porta = "evento di " + p->GetName();
                  break;
               }
            if (!f.portaPezzo && (f.nomel == "table_keydown" || f.nomel == "table_keyup"))
               f.porta = "tasto";
         }
         // a handler of a timer that the script keeps disabled: the port is who enables the timer, not the timer
         if (f.portaPezzo && f.portaPezzo->GetItemType() == eItemTimer && !TimerAbilitato(f.portaPezzo))
         {
            string n = f.portaPezzo->GetName();
            std::transform(n.begin(), n.end(), n.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
            const size_t e = ChiAbilitaIlTimer(n);
            if (e != SIZE_MAX && e != i)
            {
               f.porta += " - timer spento, lo accende " + s_funzioni[e].nome;
               livello++;
               if (s_funzioni[e].chiamate == 0)
               {
                  risolvi(e, livello); // aim at the port of whichever enables the timer
                  f.portaPezzo = s_funzioni[e].portaPezzo;
                  return;
               }
               f.portaPezzo = nullptr; // the enabler ran, so the timer is off for another reason: nothing to hit
            }
            else
               f.portaPezzo = nullptr; // nobody in the script enables it
         }
         if (!f.porta.empty() || f.chiamanti.empty())
            return;
         // no port of its own: use the port of whoever calls it
         const size_t padre = (size_t)f.chiamanti.front();
         if (s_funzioni[padre].porta.empty())
         {
            livello++;
            risolvi(padre, livello);
         }
         if (!s_funzioni[padre].porta.empty())
            f.porta = "chiamata da " + s_funzioni[padre].nome + " (" + s_funzioni[padre].porta + ")";
         f.portaPezzo = s_funzioni[padre].portaPezzo;
         return;
      }
   };
   for (size_t i = 0; i < s_funzioni.size(); i++)
      risolvi(i, 0);
   // R21F (2): A PORT WHOSE EVENT DESTROYS THE BALL IS NOT A PORT. On Pokemon Dungeon the first targeted hit went into the
   // DRAIN (log: «targeted hit on 'Drain' … the ball put in the kicker is gone (the script destroyed it)»): Drain_Hit calls
   // Drain.DestroyBall, the ball vanished and the script was left in the state the spy shows: bGameInPlay=True,
   // BallsOnPlayfield=0, bBallInPlungerLane=True — a state from which NO key restarts the game, because the start key is
   // only read while bGameInPlay is false. A player never rolls the ball into the drain to make it run: the rule is general
   // and comes from the script itself, so no part name and no table name is used here.
   for (FunzioneScript& f : s_funzioni)
   {
      if (!f.portaPezzo || !PezzoDistruggePalla(f.portaPezzo))
         continue;
      PLOGI << "R21F: port '" << f.portaPezzo->GetName() << "' of '" << f.nome
            << "' not used as a hit target: its event destroys the ball (.DestroyBall)";
      f.portaPezzo = nullptr;
      f.porta = "evento che distrugge la pallina";
   }
   size_t conPorta = 0, senza = 0;
   for (FunzioneScript& f : s_funzioni)
   {
      if (!f.chiamanti.empty() || f.portaPezzo || !f.porta.empty())
         conPorta++;
      else
         senza++;
      if (f.chiamate > 0)
         f.motivo.clear();
      else if (f.portaPezzo || !f.porta.empty())
         f.motivo = "porta non raggiunta: " + f.porta;
      else if (!f.chiamanti.empty())
         f.motivo = "chiamata da " + s_funzioni[(size_t)f.chiamanti.front()].nome + " ma mai eseguita (condizione non vera)";
      else
         f.motivo = "mai chiamata (codice morto)";
   }
   PLOGI << "R20B: entry ports: " << conPorta << " functions reachable, " << senza << " dead code, of "
         << s_funzioni.size() << " total";
}

// R20B (C): ONE targeted hit every MIRATO seconds, on the entry port NEAREST to a real ball among the functions not yet
// executed. The same port is not insisted on twice in a row (a hit that does not raise the event would block the
// rotation); a port that needs several hits stays in the list and comes back at the next round.
// R20B (6): the LAUNCH LANE zone, taken from the table's own plunger (no name): the rod is axis aligned and points
// toward lower y, its collider extends behind it. The explorer never moves a ball found here (that ball only leaves with
// the spring) and the spring is pulled only when a ball is really resting in it.
struct ZonaLancio
{
   bool presente = false;
   Plunger* plunger = nullptr;
   float x0 = 0.f, x1 = 0.f, y0 = 0.f, y1 = 0.f;
};

static ZonaLancio ZonaDelLanciatore()
{
   ZonaLancio z;
   if (!g_pplayer || !g_pplayer->m_ptable)
      return z;
   float r = 25.f;
   for (Ball* const b : g_pplayer->m_vball)
      if (b)
      {
         r = b->m_hitBall.m_d.m_radius;
         break;
      }
   for (IEditable* const p : g_pplayer->m_ptable->GetParts())
      if (p->GetItemType() == eItemPlunger)
      {
         Plunger* const pl = static_cast<Plunger*>(p);
         HitPlunger* const hp = pl->GetHitPlunger();
         if (!hp)
            continue;
         // R20B (6): the lane is the PLUNGER'S OWN COLLIDER rectangle (expanded by the ball radius), not a guess
         const FRect3D& bb = hp->m_hitBBox;
         z.plunger = pl;
         z.x0 = bb.left - r;
         z.x1 = bb.right + r;
         z.y0 = bb.top - r;
         z.y1 = bb.bottom + r;
         z.presente = true;
         break;
      }
   return z;
}

static bool NellaZonaLancio(const ZonaLancio& z, const vec3& p)
{
   return z.presente && p.x >= z.x0 && p.x <= z.x1 && p.y >= z.y0 && p.y <= z.y1;
}

// R20C (2): a ball the table keeps for itself (a captive ball never moves from where the table put it): it is not a ball
// in play, so it can neither be moved nor counted as «no free ball».
static bool Captive(Ball* const b)
{
   const auto it = s_pallaFerma.find(b);
   return it != s_pallaFerma.end() && it->second.second;
}

// R20C (6): SISTER PORTS. When a function F ran but a function F calls never did (a branch behind a condition), the
// state that branch needs is reset by the script at every new ball (MIB: ResetNewBallVariables puts LightM/LightI/LightB
// back to 0 for every ball, so CheckMIB never sees the three of them at once and LowerRamp never runs). The callers of F
// that have an entry port are a GROUP: they must be hit one right after the other with the SAME ball, not one every 5 s.
// A drop target already dropped with that ball counts as done (it cannot receive another hit).
struct GruppoPorte
{
   std::vector<IEditable*> porte;
};
static std::vector<GruppoPorte> s_gruppi;
static int s_gruppoAttivo = -1;
static std::set<IEditable*> s_gruppoFatte;
static uint32_t s_gruppoDa = 0;
static uint32_t s_ultimoColpoMirato = 0;
static bool s_periodico = false; // R20C (7): this call of ColpoMirato is the 5 s one (the turns without a ball are counted once)

// R20C (10): the cap of the attempts of a port. A DROP TARGET of a group may take 6: the group has to be replayed at every
// new ball (the script raises the targets again) and 3 attempts would use the port up before a ball with all of them up.
static bool InUnGruppo(IEditable* const p)
{
   for (const GruppoPorte& g : s_gruppi)
      if (std::find(g.porte.begin(), g.porte.end(), p) != g.porte.end())
         return true;
   return false;
}
static int TettoPorta(IEditable* const p)
{
   return (p && p->GetItemType() == eItemHitTarget && InUnGruppo(p)) ? 6 : 3;
}

static void CostruisciGruppi()
{
   s_gruppi.clear();
   for (int f = 0; f < (int)s_funzioni.size(); f++)
   {
      const FunzioneScript& F = s_funzioni[(size_t)f];
      if (F.chiamate == 0)
         continue; // F must have run: otherwise its own port is the problem, not the group
      bool ramoMorto = false;
      for (int g = 0; g < (int)s_funzioni.size() && !ramoMorto; g++)
      {
         const FunzioneScript& G = s_funzioni[(size_t)g];
         if (G.chiamate == 0 && std::find(G.chiamanti.begin(), G.chiamanti.end(), f) != G.chiamanti.end())
            ramoMorto = true; // F calls G and G never ran
      }
      if (!ramoMorto)
         continue;
      GruppoPorte gp;
      for (const int h : F.chiamanti)
      {
         const FunzioneScript& H = s_funzioni[(size_t)h];
         if (!H.portaPezzo || s_portaPezzoColpo.find(H.portaPezzo) == s_portaPezzoColpo.end())
            continue;
         if (std::find(gp.porte.begin(), gp.porte.end(), H.portaPezzo) == gp.porte.end())
            gp.porte.push_back(H.portaPezzo);
      }
      if (gp.porte.size() >= 2)
         s_gruppi.push_back(gp);
   }
   if (!s_gruppi.empty())
      PLOGI << "R20C: " << s_gruppi.size() << " groups of sister ports (a ran function with a branch that never started)";
}

// R20C (6): did the PREVIOUS targeted hit start its function? Called before the next hit of a group, so the 700 ms check is
// never overwritten by a new hit.
static void VerificaColpoPrecedente()
{
   if (s_miratoFunc >= 0 && (int32_t)(s_adesso - s_fineColpo) >= 0)
   {
      const bool partita = s_miratoFunc < (int)s_chiamate.size() && s_chiamate[(size_t)s_miratoFunc] > 0;
      if (partita)
         s_portePartite++;
      else if (s_ultimaPorta)
         s_porteMaiPartite[s_ultimaPorta]++;
      // R20C (10): NO reset of the group here: a hit that gave no event does not mean the ball is gone (the target may be
      // down from an earlier ball, and the script raises it at the next ball). The group goes on or waits.
      s_miratoFunc = -1;
   }
}


//
// A function whose entry port is a part (TargetM_Hit → «evento di TargetM») is reached by putting a ball there. But the
// table script itself can switch a port off: on MIB «Kcroco.Enabled = 0» runs at every new ball and only «LowerRamp»
// turns it back on (LowerRamp ← CheckMIB ← TargetM_Hit/TargetI_Hit/TargetB_Hit), and «Kickerdisk.Enabled = 1» is written
// only by CheckTargets. R20B skipped such a port (rightly: a disabled kicker cannot raise its Hit) but nobody went to
// open it, so Kcroco_hit / Kickerdisk_hit / Timercroco_timer could never run. The rule now: when the port is CLOSED, the
// target becomes the entry port of the function that writes <part>.Enabled = 1, following the callers up to 4 levels and
// never walking the same part twice (CheckTargets is called from Kickerdisk_Hit itself: the cycle is detected and another
// caller is used). As soon as the part reads enabled again, the port itself becomes the target once more.
struct Bersaglio
{
   IEditable* pezzo = nullptr;
   int funzione = -1;
};

// R20C (A): the part to hit to run function i: its own entry port, or — when that part is already in the chain (a cycle) —
// the port of another caller of it. «visti» are the closed parts walked so far.
static Bersaglio PortaDellaFunzione(const int i, const std::set<IEditable*>& visti)
{
   if (i < 0 || i >= (int)s_funzioni.size())
      return {};
   const FunzioneScript& f = s_funzioni[(size_t)i];
   if (f.portaPezzo && !visti.count(f.portaPezzo) && s_portaPezzoColpo.find(f.portaPezzo) != s_portaPezzoColpo.end())
      return { f.portaPezzo, i };
   for (const int c : f.chiamanti)
   {
      const FunzioneScript& g = s_funzioni[(size_t)c];
      if (g.portaPezzo && !visti.count(g.portaPezzo) && s_portaPezzoColpo.find(g.portaPezzo) != s_portaPezzoColpo.end())
         return { g.portaPezzo, c };
   }
   return {};
}

// R20C (A): the target that makes function i run, following a closed port to whoever opens it (at most 4 levels).
// «come» carries the explanation for the registry: «porta chiusa Kcroco, aperta da LowerRamp (via TargetM)».
static Bersaglio BersaglioPerFunzione(const int i, string& come)
{
   std::set<IEditable*> visti;
   std::set<int> funzioniViste;
   string catena;
   int corrente = i;
   come.clear();
   funzioniViste.insert(i);
   for (int livello = 0; livello < 4; livello++)
   {
      const Bersaglio b = PortaDellaFunzione(corrente, visti);
      if (!b.pezzo)
      {
         come = catena.empty() ? string("nessuna porta con un evento raggiungibile")
                               : catena + ", ma nessun evento raggiungibile";
         return {};
      }
      const string nomePezzo = b.pezzo->GetName();
      if (!PortaChiusa(b.pezzo))
      {
         if (!catena.empty())
            come = catena + " (via " + nomePezzo + ")";
         return b;
      }
      visti.insert(b.pezzo);
      const string chiusa = MotivoChiusura(b.pezzo);
      const size_t e = ChiApreLaPorta(b.pezzo);
      const string testa = catena.empty() ? string() : catena + ", poi ";
      if (e == SIZE_MAX)
      {
         come = testa + "porta chiusa " + nomePezzo + " (" + chiusa + "), nessuno la apre";
         return {};
      }
      if (funzioniViste.count((int)e))
      {
         // R20C (2, correction): the opener IS the function we are looking for (Kickerdisk is opened by CheckTargets, and
         // CheckTargets is the function we want): that is not a dead end, it only means the same function must be reached
         // through ANOTHER caller. The walk continues and PortaDellaFunzione() skips the ports already in «visti».
         if (visti.size() >= 4)
         {
            come = testa + "porta chiusa " + nomePezzo + ", si riapre da sola";
            return {};
         }
      }
      else
         funzioniViste.insert((int)e);
      catena = testa + "porta chiusa " + nomePezzo + ", aperta da " + s_funzioni[e].nome;
      corrente = (int)e;
   }
   come = catena + " (catena di 4 livelli)";
   return {};
}

static void ColpoMirato()
{
   // R20B (4): a capture is pending (a ball was put in a kicker less than 3 s ago): wait, the release has to finish first
   if (s_pallaColpita)
      return;
   if (!g_pplayer)
      return;
   VerificaColpoPrecedente(); // R20C (6): before a new hit of a group, close the check of the previous one
   // R20B (5): a targeted hit only while a game is REALLY running, i.e. a ball moved in the last 5 s of game, and only on
   // a MOVING ball: a still ball is a ball the table keeps (drain, launch lane, ball lock) and is never moved.
   // R20B (5): first choice, a ball that is MOVING (the game is really running). If nothing moves, the table is idle: a
   // parked ball (out of play, NOT held by a kicker) is the only way to wake it up, and using it is not «during a game»
   // because nothing has moved for 10 s. A ball held by a kicker is never used, never released.
   const ZonaLancio zona = ZonaDelLanciatore(); // R20B (6): never take the ball of the launch lane
   vec3 bp = vec3(0.f, 0.f, 0.f);
   bool ok = false;
   for (size_t i = 0; i < g_pplayer->m_vball.size(); i++)
   {
      Ball* const c = g_pplayer->m_vball[i];
      if (c && !c->m_hitBall.m_d.m_lockedInKicker && c->m_hitBall.m_d.m_vel.LengthSquared() > 1.f
          && !NellaZonaLancio(zona, c->GetPosition()))
      {
         bp = c->GetPosition();
         ok = true;
         break;
      }
   }
   if (!ok)
      for (size_t i = 0; i < g_pplayer->m_vball.size(); i++)
      {
         Ball* const c = g_pplayer->m_vball[i];
         if (c && !c->m_hitBall.m_d.m_lockedInKicker && !NellaZonaLancio(zona, c->GetPosition()))
         {
            bp = c->GetPosition();
            ok = true;
            break;
         }
      }
   if (!ok)
   {
      // R20C (C): WHY there was no ball to move, counted and written in the registry (a run that lost two thirds of its
      // turns must say where the balls were): no ball object at all, every ball held by a kicker or a hole (the explorer
      // never frees those), only balls inside the launch lane (the spring is their only way out), or balls that are
      // simply still while a game is running.
      bool nessuna = true, tutteKicker = true, tutteCorsia = true;
      for (Ball* const c : g_pplayer->m_vball)
      {
         if (!c || Captive(c))
            continue; // R20C (2): the captive balls of the table are not balls in play
         nessuna = false;
         if (!c->m_hitBall.m_d.m_lockedInKicker)
            tutteKicker = false;
         if (!NellaZonaLancio(zona, c->GetPosition()))
            tutteCorsia = false;
      }
      const char* motivo = "palline ferme ma partita in corso";
      if (nessuna)
         motivo = "nessuna pallina sul tavolo";
      else if (tutteKicker)
         motivo = "tutte le palline in un kicker";
      else if (tutteCorsia)
         motivo = "solo palline nella corsia di lancio";
      // R20C (7): counted once per 5 s of play, not once per call (a group asks for a hit every 700 ms).
      if (s_periodico)
      {
         if (nessuna)
            s_senzaPallinaNessuna++;
         else if (tutteKicker)
            s_senzaPallinaKicker++;
         else if (tutteCorsia)
            s_senzaPallinaCorsia++;
         else
            s_senzaPallinaFerme++;
      }
      // R20C (7): a group of sister ports cannot be completed with this ball: it starts again from the first port at the
      // next ball, instead of carrying a half done group over (the script resets the lights at every new ball).
      if (s_gruppoAttivo >= 0)
      {
         s_gruppoAttivo = -1;
         s_gruppoFatte.clear();
      }
      // R20C (2): the reason of every turn without a ball goes to the log, with the numbers that make it checkable: how
      // many ball objects, how many held by a kicker, how many inside the launch lane, and how long the table has been
      // still. Without these numbers the counter «in_kicker: 73» could not be explained.
      int totale = 0, inKicker = 0, inCorsia = 0, inMovimento = 0;
      for (Ball* const c : g_pplayer->m_vball)
      {
         if (!c)
            continue;
         totale++;
         const bool nelKicker = c->m_hitBall.m_d.m_lockedInKicker;
         const bool inCorsiaOra = NellaZonaLancio(zona, c->GetPosition());
         if (nelKicker)
            inKicker++;
         if (inCorsiaOra)
            inCorsia++;
         if (!nelKicker && !inCorsiaOra && c->m_hitBall.m_d.m_vel.LengthSquared() > 1.f)
            inMovimento++;
      }
      PLOGI << "R20C: no ball to move (" << motivo << "): balls " << totale << ", captive " << s_captive << ", held by a kicker "
            << inKicker << ", in the launch lane " << inCorsia << ", moving out of the lane " << inMovimento << ", still for "
            << (s_adesso - s_ultimoMovimento) << " ms of game";
      if (tutteKicker && !nessuna)
      {
         // R20C (3): WHICH kickers are holding the balls, by name: without this the stall cannot be explained or fixed.
         string occupati;
         for (KickerHitCircle* const kc : s_kickerSfere)
            if (kc && kc->m_pHitBall && kc->m_pkicker)
               occupati += (occupati.empty() ? string() : string(", ")) + kc->m_pkicker->GetName();
         PLOGI << "R20C: kickers holding a ball: " << occupati;
      }
      s_pallineServite++;
      // R20B (5): nothing is ever created or destroyed, and a still table is never disturbed: if no ball moved, the credit
      // and the start key go out at once (never during a game); otherwise only the launch action is sent.
      // R20C (2): when EVERY ball is held by a kicker the table cannot give a free ball by itself (the explorer never frees
      // a ball the script keeps), so the credit + start go out after 2 s of quiet instead of 10 — it is what a player does
      // when no ball is in play — and never more often than every 5 s.
      const uint32_t attesaGettone = (tutteKicker && !nessuna) ? 2000u : 10000u;
      if ((int32_t)(s_adesso - s_ultimoMovimento) >= (int32_t)attesaGettone
          && (int32_t)(s_adesso - s_ultimoAvvio) >= 5000 && s_rassegnaTasto < 0) // R21F: never in the middle of a key review
      {
         GettoneEVia(); // R21F: the coin + start is sent in one place (it also remembers whether it has to be checked)
         s_ultimoAvvio = s_adesso;
         s_partite++;
         s_atteseGettone++;
         PLOGI << "R20B: table idle for 10 s, coin + start sent at once (" << s_partite << "), why no ball: " << motivo;
      }
      else if (!g_pplayer->m_vball.empty())
      {
         // R20B (6): the spring is pulled by the launch-lane block in Fotogramma, only with a ball resting in the lane;
         // here nothing is pressed, so a spring is never pulled on an empty lane.
         s_ultimoLancio = s_adesso;
      }
      s_miratiSenzaPorta++;
      return;
   }
   // R20C (B): ROTATION instead of «the nearest one always». Every port gets at most 3 attempts (the side alternates as
   // before); among the ports with FEWER attempts the nearest wins, so the ports that were never tried (TargetM, TargetB,
   // Target6, Target10, Target11, TargetJ, Target1, Target2, LeftRampDone, sw2a, CapTrigger1 …) are reached in turn and
   // one single port can no longer eat the 40 targeted hits (R20B: sw4 6, lock 4, swPlungerRest 4, sw9 3, Drain 3 …).
   // A port the script has just ENABLED again (a kicker back in play) comes before everything: the script switches it off
   // at every new ball, so the moment it is on again is the only chance to run its <Kicker>_Hit path.
   IEditable* migliore = nullptr;
   int miglioreFunc = -1;
   int miglioreTent = 0;
   bool miglioreKicker = false;
   float miglioreD = 1e30f;
   std::set<IEditable*> giaScelti;
   // R20C (6): the group of sister ports already being worked goes first: the next port of the group, with the same ball.
   IEditable* delGruppo = nullptr;
   int delGruppoFunc = -1;
   if (s_gruppoAttivo >= 0 && s_gruppoAttivo < (int)s_gruppi.size())
   {
      if ((int32_t)(s_adesso - s_gruppoDa) > 20000)
      {
         s_gruppoAttivo = -1; // too old (the ball is gone): back to the normal rotation
         s_gruppoFatte.clear();
      }
      else
         for (IEditable* const p : s_gruppi[(size_t)s_gruppoAttivo].porte)
         {
            if (s_gruppoFatte.count(p) || s_tentativi[p] >= 3 || s_porteEsito.count(p))
               continue;
            if (p->GetItemType() == eItemHitTarget && static_cast<const HitTarget*>(p)->m_d.m_isDropped
                && !s_gruppoFatte.count(p))
               continue; // R20C (10): down from another ball: the script raises it at the next ball, then it can be hit
            if (s_tentativi[p] >= TettoPorta(p))
               continue;
            if (s_portaPezzoColpo.find(p) == s_portaPezzoColpo.end())
               continue;
            delGruppo = p;
            for (size_t fi = 0; fi < s_funzioni.size(); fi++)
               if (s_funzioni[fi].portaPezzo == p)
               {
                  delGruppoFunc = (int)fi;
                  break;
               }
            break;
         }
   }
   // R20C (1, correction): the state of every port part is observed HERE, at every targeted hit. A part that was closed and
   // is open now has just been switched on by the script: only that one gets the precedence, and only for 3 attempts.
   for (const FunzioneScript& fo : s_funzioni)
   {
      IEditable* const p = fo.portaPezzo;
      if (!p)
         continue;
      const bool aperta = !PortaChiusa(p);
      const auto it = s_portaAperta.find(p);
      if (it == s_portaAperta.end())
         s_portaAperta[p] = aperta; // first sight: nothing has been «switched on again» yet
      else if (aperta && !it->second)
      {
         it->second = aperta;
         s_tentDaRiaccensione[p] = 0;
         PLOGI << "R20C: port '" << p->GetName() << "' opened again by the script";
      }
      else
         it->second = aperta;
   }
   for (size_t fi = 0; fi < s_funzioni.size(); fi++)
   {
      FunzioneScript& f = s_funzioni[fi];
      if (f.chiamate > 0 || !f.portaPezzo)
         continue;
      string come;
      const Bersaglio b = BersaglioPerFunzione((int)fi, come);
      if (!b.pezzo)
      {
         // R20C (A): nothing to hit for this function (a port that nobody opens, or a closed port with no opener): said
         // once per function in the log and kept in the registry, never retried blindly.
         if (f.chiusura != come)
         {
            f.chiusura = come;
            PLOGI << "R20C: '" << f.nome << "' not hittable: " << come;
         }
         continue;
      }
      f.chiusura.clear();
      if (s_porteEsito.count(b.pezzo))
         continue; // R20C (5): the explorer created a loop there: the port is tried without result, for good
      if (s_tentativi[b.pezzo] >= TettoPorta(b.pezzo))
         continue; // R20C (6/10): ONE counter that never resets -> at most 3 attempts per port (6 for a drop target of a group)
      if (giaScelti.count(b.pezzo))
         continue; // the same part is the port of several functions: one candidate is enough
      giaScelti.insert(b.pezzo);
      const Vertex2D c = b.pezzo->GetCenter();
      const float d = (c.x - bp.x) * (c.x - bp.x) + (c.y - bp.y) * (c.y - bp.y);
      const int tent = s_tentativi[b.pezzo];
      // R20C (1, correction): a kicker wins only when the script has JUST switched it on (closed at the previous look, open
      // now) and it has had fewer than 3 attempts since then; every other port, kickers included, follows the rotation.
      const auto itRi = s_tentDaRiaccensione.find(b.pezzo);
      const bool kicker = itRi != s_tentDaRiaccensione.end() && itRi->second < 3 && tent < 3;
      const bool meglio = migliore == nullptr
         || (kicker && !miglioreKicker)
         || (kicker == miglioreKicker
             && ((tent >= 3) < (miglioreTent >= 3)
                 || ((tent >= 3) == (miglioreTent >= 3) && (tent < miglioreTent || (tent == miglioreTent && d < miglioreD)))));
      if (meglio)
      {
         migliore = b.pezzo;
         miglioreFunc = b.funzione;
         miglioreTent = tent;
         miglioreKicker = kicker;
         miglioreD = d;
      }
   }
   if (delGruppo)
   {
      migliore = delGruppo; // the group wins over the rotation
      miglioreFunc = delGruppoFunc;
   }
   if (!migliore)
   {
      // R20C (10+12+14): no port left to hit: instead of leaving the explorer silent (the longest pause between two CPU
      // actions was 38-40 s), the coin + start goes out, at most once every 20 s. It also goes out while a ball is in play:
      // a credit is harmless and the start does nothing during a game on a table that counts its balls (MIB does), so the
      // pause between two CPU actions stays under 30 s.
      if ((int32_t)(s_adesso - s_ultimoAvvio) >= 15000 && s_rassegnaTasto < 0) // R21F: never in the middle of a key review
      {
         GettoneEVia(); // R21F: the coin + start is sent in one place (it also remembers whether it has to be checked)
         s_ultimoAvvio = s_adesso;
         s_partite++;
         s_atteseGettone++;
         PLOGI << "R20C: no port left to hit, coin + start sent (" << s_partite << ")";
      }
      s_miratiSenzaPorta++;
      return;
   }
   // R20C (6): a port of a group starts (or keeps) the group; the port just hit counts as done for this ball.
   if (s_gruppoAttivo < 0)
      for (int gi = 0; gi < (int)s_gruppi.size(); gi++)
         if (std::find(s_gruppi[(size_t)gi].porte.begin(), s_gruppi[(size_t)gi].porte.end(), migliore)
             != s_gruppi[(size_t)gi].porte.end())
         {
            s_gruppoAttivo = gi;
            s_gruppoFatte.clear();
            s_gruppoDa = s_adesso;
            PLOGI << "R20C: group of sister ports started (" << s_gruppi[(size_t)gi].porte.size() << " ports)";
            break;
         }
   if (s_gruppoAttivo >= 0 && s_gruppoAttivo < (int)s_gruppi.size())
   {
      s_gruppoFatte.insert(migliore);
      bool restano = false;
      for (IEditable* const p : s_gruppi[(size_t)s_gruppoAttivo].porte)
         if (!s_gruppoFatte.count(p) && s_tentativi[p] < TettoPorta(p))
            restano = true;
      if (!restano)
      {
         PLOGI << "R20C: group of sister ports completed";
         s_gruppoAttivo = -1;
         s_gruppoFatte.clear();
      }
   }
   const auto it = s_portaPezzoColpo.find(migliore);
   if (it == s_portaPezzoColpo.end())
   {
      s_miratiSenzaPorta++;
      return;
   }
   s_ultimaPorta = migliore;
   // R20B (2): the side of the approach alternates at every attempt: if the first one did not raise the event, the
   // second one comes from the other side (a bumper or a target can be one-way).
   const int tentativi = s_tentativi[migliore]++;
   if (s_tentDaRiaccensione.find(migliore) != s_tentDaRiaccensione.end())
      s_tentDaRiaccensione[migliore]++;
   if (miglioreFunc >= 0 && miglioreFunc < (int)s_funzioni.size())
      s_funzioni[(size_t)miglioreFunc].tentativi++;
   const size_t prima = FunzioniEseguite();
   ColpisciConPalla(it->second, (tentativi % 2) == 1);
   s_miratoFunc = miglioreFunc;
   // R20C (9): the outcome of a hit on a TARGET is immediate (the drop is seen at once), so the sister port can follow
   // after 300 ms; for the other parts the check stays at 700 ms.
   const bool suTarget = migliore->GetItemType() == eItemHitTarget;
   s_fineColpo = s_adesso + (suTarget ? 300 : 700);
   s_ultimoColpoMirato = s_adesso; // R20C (6): pace of the hits inside a group
   s_miratiFatti++;
   PLOGI << "R20C: targeted hit on '" << migliore->GetName() << "' attempt " << (tentativi + 1) << " (function '"
         << (miglioreFunc >= 0 ? s_funzioni[(size_t)miglioreFunc].nome : string("?")) << "', fewest attempts first: "
         << prima << "/" << s_funzioni.size() << " executed), ball at " << bp.x << "," << bp.y;
}

static string J(const string& s)
{
   string o;
   o.reserve(s.size() + 8);
   for (const char c : s)
   {
      if (c == '"' || c == '\\')
      {
         o += '\\';
         o += c;
      }
      else if ((unsigned char)c < 0x20)
         o += ' ';
      else
         o += c;
   }
   return o;
}

static void Scrivi()
{
   std::error_code ec;
   std::filesystem::create_directories(s_cartella, ec);
   const std::filesystem::path f = s_cartella / "registro_gioco.json";
   std::ofstream o(f, std::ios::trunc);
   if (!o)
   {
      PLOGE << "RegistroGioco: cannot write " << f.string();
      return;
   }
   // summary per part and field: how many changes, min/max when the values are numbers, else the set of the values seen
   struct Riep
   {
      int n = 0;
      string tipo;
      bool numerico = true;
      double mn = 0.0, mx = 0.0;
      std::vector<string> valori;
   };
   std::map<string, Riep> riep;
   for (const Evento& e : s_eventi)
   {
      const string k = e.pezzo + "|" + e.campo;
      Riep& r = riep[k];
      r.tipo = e.tipo;
      char* fine = nullptr;
      const double d = strtod(e.valore.c_str(), &fine);
      const bool num = fine && *fine == 0 && !e.valore.empty();
      if (r.n == 0)
      {
         r.numerico = num;
         r.mn = r.mx = num ? d : 0.0;
      }
      else if (num && r.numerico)
      {
         r.mn = std::min(r.mn, d);
         r.mx = std::max(r.mx, d);
      }
      else
         r.numerico = false;
      if ((!num || CampoDiscreto(e.campo.c_str())) && r.valori.size() < 20
          && std::find(r.valori.begin(), r.valori.end(), e.valore) == r.valori.end())
         r.valori.push_back(e.valore); // R20C (13): a colour/code is listed by value, not only as min/max
      r.n++;
   }
   o << "{\n";
   o << "  \"formato_versione\": 1,\n";
   o << "  \"fotogrammi\": " << s_fotogrammi << ",\n";
   o << "  \"durata_ms\": " << (s_adesso - s_t0) << ",\n";
   o << "  \"eventi_totali\": " << s_eventi.size() << ",\n";
   o << "  \"campi\": " << riep.size() << ",\n";
   // R20A: the exploration itself (seed to replay the same run, game and real seconds, coverage curve)
   o << "  \"seme\": " << s_seme << ",\n";
   o << "  \"partite\": " << s_partite << ",\n";
   o << "  \"secondi_gioco\": " << Num((float)((s_adesso - s_t0) / 1000.0)) << ",\n";
   o << "  \"secondi_reali\": " << Num((float)s_secondiReali) << ",\n";
   o << "  \"rapporto_tempo\": " << Num((float)(s_secondiReali > 0.0 ? ((s_adesso - s_t0) / 1000.0) / s_secondiReali : 0.0)) << ",\n";
   o << "  \"stati_distinti\": " << s_statiDistinti << ",\n";
   o << "  \"cambi_scartati\": " << s_cambiScartati << ",\n";
   o << "  \"colpi_non_colpibili\": " << s_colpiNonColpibili << ",\n";
   o << "  \"colpi_saltati\": " << s_colpiSaltati << ",\n";
   o << "  \"porte_occupate\": " << s_porteOccupate << ",\n"; // R20B (D): kicker/hole already holding a ball
   o << "  \"copertura\": [";
   for (size_t i = 0; i < s_curva.size(); i++)
      o << (i ? ", " : "") << "{\"t\": " << s_curva[i].first << ", \"stati\": " << s_curva[i].second << "}";
   o << "],\n";
   // R20B (A+F): the coverage of the SCRIPT. Functions total / really executed / percentage, the curve every 10 s and
   // every function that never ran with its reason (dead code, entry port not reached, inside an ExecuteGlobal include).
   {
      const size_t eseguite = FunzioniEseguite();
      o << "  \"script\": {\"funzioni_totali\": " << s_funzioni.size() << ", \"funzioni_eseguite\": " << eseguite
        << ", \"percentuale\": " << Num(s_funzioni.empty() ? 0.f : (float)(100.0 * (double)eseguite / (double)s_funzioni.size())) << ",\n";
      o << "    \"colpi_mirati\": " << s_miratiFatti << ", \"colpi_senza_porta\": " << s_miratiSenzaPorta << ",\n"; // R20B (C)
      o << "    \"porte_partite\": " << s_portePartite << ", \"sblocchi\": " << s_sblocchi << ", \"cicli\": " << s_cicli
        << ", \"palline_servite\": " << s_pallineServite << ",\n"; // R20B (1+4), R20C (2)
      o << "    \"rassegne\": " << s_rassegne << ",\n"; // R21F: key reviews sent because a coin + start gave no ball in 5 s
      o << "    \"unhit_teletrasporto\": " << s_unhitTeletrasporto << ",\n"; // R21F (1e): triggers left by a teleport
      // R20C (C): why a targeted hit found no free ball, per reason (measured on the run, not guessed).
      o << "    \"senza_pallina\": {\"nessuna\": " << s_senzaPallinaNessuna << ", \"in_kicker\": " << s_senzaPallinaKicker
        << ", \"in_corsia\": " << s_senzaPallinaCorsia << ", \"ferme\": " << s_senzaPallinaFerme
        << ", \"attese_gettone\": " << s_atteseGettone << ", \"captive\": " << s_captive << "},\n";
      o << "    \"porte_che_non_partono\": [";
      {
         bool primoP = true;
         for (const auto& [p, n] : s_porteMaiPartite)
         {
            if (n <= 0)
               continue;
            string nm = p ? p->GetName() : string("?");
            o << (primoP ? "\n" : ",\n") << "      {\"pezzo\": \"" << J(nm) << "\", \"colpi\": " << n << "}";
            primoP = false;
         }
         o << (primoP ? "],\n" : "\n    ],\n");
      }
      o << "    \"curva\": [";
      for (size_t i = 0; i < s_curvaScript.size(); i++)
         o << (i ? ", " : "") << "{\"t\": " << s_curvaScript[i].first << ", \"eseguite\": " << s_curvaScript[i].second << "}";
      o << "],\n    \"non_eseguite\": [";
      bool primo = true;
      for (const FunzioneScript& f : s_funzioni)
      {
         if (f.chiamate > 0)
            continue;
         o << (primo ? "\n" : ",\n") << "      {\"nome\": \"" << J(f.nome) << "\", \"riga\": " << f.riga << ", \"motivo\": \""
           << J(f.motivo.empty() ? string("da classificare") : f.motivo) << "\", \"porta\": \"" << J(f.porta) << "\"";
         // R20C (B): how many targeted hits were aimed at this function's port, and (A) the closed port that could not be
         // hit and who opens it.
         o << ", \"tentativi\": " << f.tentativi;
         if (!f.chiusura.empty())
            o << ", \"chiusura\": \"" << J(f.chiusura) << "\"";
         if (!f.chiamanti.empty())
         {
            o << ", \"chiamanti\": [";
            for (size_t c = 0; c < f.chiamanti.size(); c++)
               o << (c ? ", " : "") << "\"" << J(s_funzioni[(size_t)f.chiamanti[c]].nome) << "\"";
            o << "]";
         }
         o << "}";
         primo = false;
      }
      o << (primo ? "]" : "\n    ]") << "\n  },\n";
   }
   o << "  \"eventi\": [\n";
   for (size_t i = 0; i < s_eventi.size(); i++)
   {
      const Evento& e = s_eventi[i];
      o << "    {\"t\": " << e.t << ", \"pezzo\": \"" << J(e.pezzo) << "\", \"tipo\": \"" << e.tipo << "\", \"campo\": \"" << J(e.campo)
        << "\", \"valore\": \"" << J(e.valore) << "\"}" << (i + 1 < s_eventi.size() ? ",\n" : "\n");
   }
   o << "  ],\n";
   o << "  \"riepilogo\": {\n";
   size_t i = 0;
   for (const auto& [k, r] : riep)
   {
      o << "    \"" << J(k) << "\": {\"n\": " << r.n << ", \"tipo\": \"" << r.tipo << "\"";
      if (r.numerico)
         o << ", \"min\": " << Num((float)r.mn) << ", \"max\": " << Num((float)r.mx);
      if (!r.valori.empty())
      {
         o << ", \"valori\": [";
         for (size_t v = 0; v < r.valori.size(); v++)
            o << (v ? ", " : "") << "\"" << J(r.valori[v]) << "\"";
         o << "]";
      }
      o << "}" << (++i < riep.size() ? ",\n" : "\n");
   }
   o << "  }\n}\n";
   PLOGI << "RegistroGioco: " << s_eventi.size() << " changes on " << riep.size() << " part/field pairs, " << s_fotogrammi << " frames, "
         << (s_adesso - s_t0) << " ms -> " << f.string();
}

// ---------------------------------------------------------------------------------------------------------------------
// Every frame

void Fotogramma()
{
   if (s_fine || !g_pplayer || !g_pplayer->m_ptable)
      return;
   if (!g_pplayer->IsPlaying())
      return;
   InitEsploratore();
   s_adesso = g_pplayer->m_time_msec;
   if (s_fotogrammi == 0)
   {
      s_t0 = s_adesso;
      s_prossimaCurva = s_adesso + s_coperturaOgniMs;
      s_ultimoStatoNuovo = s_adesso;
      s_ultimaPallina = s_adesso;
      s_successivoLancio = s_adesso + 3000;
      s_ultimoMovimento = s_adesso - 20000; // R20B (5): the first coin+start may go out at once, the table is idle
      s_prossimoColpo = s_adesso + 1000;
      s_prossimoMirato = s_adesso + s_miratoOgniMs; // R20B (C)
   }
   s_fotogrammi++;

   // state of every part and of the ball
   int i = 0;
   for (IEditable* const p : g_pplayer->m_ptable->GetParts())
   {
      string nome = p->GetName();
      if (nome.empty())
         nome = "pezzo" + NumI(i);
      LeggiPezzo(p, nome, TipoNome(p->GetItemType()));
      i++;
   }
   for (size_t b = 0; b < g_pplayer->m_vball.size(); b++)
   {
      Ball* const bl = g_pplayer->m_vball[b];
      if (!bl)
         continue; // R20A: no probe balls any more (the explorer moves an existing ball), so every ball is the table's
      LeggiPallina(bl, "palla" + NumI((int)b));
   }
   // R20C (2): is a ball a CAPTIVE one, i.e. has it never moved from where the table put it? Two of them are part of the
   // table itself (MIB: InitCaptive CapTrigger1, CapWall1, Array(CapKicker1, CapKicker1a)) and they are always inside a
   // kicker: counting them as «no free ball» hid the real cause of the lost turns.
   {
      int captive = 0;
      for (Ball* const bl : g_pplayer->m_vball)
      {
         if (!bl)
            continue;
         const vec3 p = bl->GetPosition();
         const auto it = s_pallaFerma.find(bl);
         if (it == s_pallaFerma.end())
            s_pallaFerma[bl] = { p, true }; // first sight: not moved (yet)
         else if (it->second.second && (p - it->second.first).LengthSquared() > 1.f)
            it->second.second = false;      // it moved: it is a real ball
         if (s_pallaFerma[bl].second)
            captive++;
      }
      s_captive = captive;
   }
   LeggiScript();
   LeggiTavolo(); // R20A: route C, the appearance properties of the table itself
   s_inizializzato = true;

   // R20A: explorer, see the note above the scenario helpers
   const uint32_t dt = s_adesso - s_t0;
   const bool palline = !g_pplayer->m_vball.empty();

   // R20B (5): is a ball really moving? A still ball is a ball the table keeps (drain, launch lane, ball lock): the
   // explorer must not use it and must not start a new game while the table is busy with it.
   // R20C (C): the LAUNCH LANE is not the playfield and a ball held by a kicker is frozen: neither of the two is a game in
   // progress. R20B counted them as «the table is moving», so a ball jittering in the shooter lane for 280 s of game made
   // every idle test fail: no coin + start, no targeted hit (the lane ball may not be touched), the spring not pulled
   // because the ball was not perfectly still. That single mistake is the 79 turns without a free ball.
   const ZonaLancio zona = ZonaDelLanciatore(); // R20B (6): never take the ball of the launch lane
   for (Ball* const bl : g_pplayer->m_vball)
      if (bl && !bl->m_hitBall.m_d.m_lockedInKicker && bl->m_hitBall.m_d.m_vel.LengthSquared() > 1.f
          && !NellaZonaLancio(zona, bl->GetPosition()))
      {
         s_ultimoMovimento = s_adesso;
         break;
      }

   if (!s_porteLette && dt >= 2000)
   {
      CostruisciColpi();
      Classifica(); // R20B (B): entry ports of the functions that never ran, and the dead code
      CostruisciGruppi(); // R20C (6): groups of sister ports (a ran function with a branch that never started)
      s_porteLette = true;
   }
   if (palline)
      s_ultimaPallina = s_adesso;
   // R21F: did the last coin + start give a ball? If it did not, the key review goes out (see RassegnaTasti): the table is
   // not waiting for a credit, it is waiting for keys (the high-score name entry eats the start key on many tables).
   // Called BEFORE the coin + start blocks below: the two never act in the same frame.
   RassegnaTasti();
   // R20A: several games in a row. There is NO reliable "game in play" flag for a generic table and some tables keep
   // ball objects on the table even before the game starts (MIB has two), so the emptiness of the ball list cannot be
   // used. The explorer does what a player does: credit + start now and then. While a game is running the start key
   // changes nothing on the tables that check their own ball count (MIB does), and when the previous game is over the
   // same pair starts the next one. Never a tilt.
   if (dt >= 2500 && (int32_t)(s_adesso - s_ultimoAvvio) >= 20000 && (int32_t)(s_adesso - s_ultimoMovimento) >= 10000
       && s_rassegnaTasto < 0) // R21F: never in the middle of a key review
   {
      s_ultimoAvvio = s_adesso;
      s_partite++;
      GettoneEVia(); // R21F: the coin + start is sent in one place (it also remembers whether it has to be checked)
      s_successivoLancio = s_adesso + 1000;
      PLOGI << "R20A: coin + start sent (" << s_partite << "), balls on the table: " << g_pplayer->m_vball.size();
   }

   // R20B (6): the launch is a REAL pull: the key stays down until the spring is fully retracted (the plunger's own
   // position, read from the engine), then it is released. The key is never pressed when no ball is resting in the launch
   // lane: a spring pulled with no ball is a launch to nothing. A ball in the lane is never moved by the explorer.
   {
      // R20C (C): a ball INSIDE the plunger's own rectangle is enough, even if it is still bouncing there: R20B waited for
      // a still ball (speed^2 <= 4) and a ball jittering in the lane kept the spring from being pulled for minutes. The
      // spring is never pulled on an empty lane (inCorsia == nullptr), so there is still no launch to nothing.
      Ball* inCorsia = nullptr;
      float quiete = 1e9f;
      for (Ball* const bl : g_pplayer->m_vball)
         if (bl && !bl->m_hitBall.m_d.m_lockedInKicker && NellaZonaLancio(zona, bl->GetPosition()))
         {
            inCorsia = bl;
            quiete = bl->m_hitBall.m_d.m_vel.LengthSquared();
            break;
         }
      if (inCorsia && s_corsiaDa == 0)
         s_corsiaDa = s_adesso + 1; // +1 so that 0 always means «lane empty»
      else if (!inCorsia)
         s_corsiaDa = 0;
      const bool fermo = quiete <= 4.f;                                                        // resting against the rod
      const bool insistente = inCorsia && (uint32_t)(s_adesso - (s_corsiaDa - 1)) >= 800;      // bouncing there: pull anyway
      if (!s_lancioInCorso)
      {
         if (inCorsia && zona.plunger && (fermo || insistente) && (int32_t)(s_adesso - s_successivoLancio) >= 0)
         {
            s_lancioInCorso = true;
            s_inizioLancio = s_adesso;
            s_ultimaPosPlunger = 1e9f;
            s_posStabile = 0;
            Tasto(g_pplayer->m_pininput.GetLaunchBallActionId(), true);
            PLOGI << "R20B: ball resting in the launch lane, spring pulled";
         }
      }
      else
      {
         float pospl = 1e9f; // R20B (6): the engine's own plunger position (the unit does not matter here)
         if (zona.plunger)
            zona.plunger->Position(&pospl);
         // the spring is pulled until the rod STOPS moving (fully retracted), never released after a fixed time
         if (std::fabs(pospl - s_ultimaPosPlunger) > 0.01f)
         {
            s_ultimaPosPlunger = pospl;
            s_posStabile = 0;
         }
         else
            s_posStabile++;
         const uint32_t tenuto = s_adesso - s_inizioLancio;
         const bool tutta = tenuto >= 150 && s_posStabile >= 3;
         if (!inCorsia || tutta || tenuto >= 1200)
         {
            s_lancioInCorso = false;
            s_successivoLancio = s_adesso + 1500;
            Tasto(g_pplayer->m_pininput.GetLaunchBallActionId(), false);
            PLOGI << "R20B: spring released after " << tenuto << " ms, rod at " << pospl;
         }
      }
   }

   FlipperAutomatici();

   // R20B (C): NO hit every 250 ms any more (that teleported the ball four times a second and no real game could
   // develop). The table is left to play by itself (coin + start, real launch, automatic flippers, multiball) and every
   // MIRATO seconds ONE existing ball is moved onto the entry port NEAREST to it among the functions not yet executed;
   // then the game goes on. A function that needs several hits stays in the list and comes back at the next round.
   // R20C (6): a group of sister ports is hit one port after the other as soon as the previous hit is over (700 ms), so
   // the state the script builds (three lights on) is complete before the ball is lost; everything else keeps the 5 s pace.
   const bool gruppoPronto = s_gruppoAttivo >= 0
      && (s_miratoFunc < 0 || (int32_t)(s_adesso - s_fineColpo) >= 0)
      && (int32_t)(s_adesso - s_ultimoColpoMirato) >= 700;
   if (s_porteLette && ((int32_t)(s_adesso - s_prossimoMirato) >= 0 || gruppoPronto))
   {
      if ((int32_t)(s_adesso - s_prossimoMirato) >= 0)
         s_prossimoMirato = s_adesso + s_miratoOgniMs;
      // R20C (7): a turn without a ball is counted once per 5 s of play, not once per call (a group asks for a hit every
      // 700 ms: counting each call reported 750 «no ball» turns instead of the real ones).
      s_periodico = (int32_t)(s_adesso - s_ultimoColpoMirato) >= (int32_t)s_miratoOgniMs;
      ColpoMirato();
   }

   // R20B (1): a ball captured by a kicker or a hole that the script does not release within 3 s of game blocks the
   // game exactly as on a real machine. It is released with the kicker's OWN Kick (the same call the table script makes:
   // the kicker's own orientation, a moderate force), never by touching lockedInKicker / m_pHitBall by hand. If the
   // script releases the ball itself, nothing is done.
   if (s_pallaColpita && s_kickerColpito)
   {
      // R20B (5): ONLY the ball the explorer moved, and ONLY inside the kicker it moved it into. A ball the table keeps
      // on purpose (drain, launch lane, ball lock) is never touched: releasing those stops the game from starting.
      KickerHitCircle* const kc = s_kickerColpito;
      const bool inGioco = std::find(g_pplayer->m_vball.begin(), g_pplayer->m_vball.end(), s_pallaColpita) != g_pplayer->m_vball.end();
      // R20C (3): the ball needs a few frames to be captured (the hit test of the kicker runs after this hook), so «not
      // captured» is only believed after 500 ms. R20B gave up on the very next frame, so the pending release was dropped
      // at once (0 «sblocchi» in every run) and a ball the explorer had put in a kicker that the script does not kick
      // stayed there for the rest of the game.
      const bool catturata = inGioco && kc->m_pHitBall == &s_pallaColpita->m_hitBall && s_pallaColpita->m_hitBall.m_d.m_lockedInKicker;
      const bool passato500 = (int32_t)(s_adesso - s_istanteCattura) >= 500;
      if (!inGioco)
      {
         PLOGI << "R20C: the ball put in the kicker is gone (the script destroyed it)";
         s_pallaColpita = nullptr;
         s_kickerColpito = nullptr;
      }
      else if (passato500 && !catturata)
      {
         s_pallaColpita = nullptr;
         s_kickerColpito = nullptr; // released by the script (or never taken)
      }
      else if (catturata)
      {
         // R20C (2): the same kicker taking the ball the explorer moved TWICE within 10 s of game is a loop the explorer
         // itself created (KsaveR.kick sends the ball against a wall that is still collidable and it falls back in): the
         // port is marked «tried without result» (it goes behind every other port) and the ball is put back where it was
         // before the hit. ONLY that ball is moved; a ball the table keeps is never touched.
         const auto itC = s_catturaDi.find(kc);
         if (itC == s_catturaDi.end() || (int32_t)(s_adesso - itC->second) > 10000)
            s_catturaDi[kc] = s_adesso;
         else
         {
            Kicker* const kick = kc->m_pkicker;
            kick->Kick(kick->m_d.m_orientation, 8.f, 0.f);
            LasciaVolumi(s_pallaColpita, "pallina rimessa dov'era"); // R21F (1e): same rule for the way back
            s_pallaColpita->SetPosition(s_posPrimaDelColpo);
            s_pallaColpita->SetVelocity(vec3(0.f, 0.f, 0.f));
            s_porteEsito[kick] = true; // R20C (5): tried without result for good (never put back into the rotation)
            s_sblocchi++;
            s_cicli++;
            PLOGI << "R20C: kicker '" << kick->GetName() << "' took the moved ball again within 10 s: port tried without result, ball put back at "
                  << s_posPrimaDelColpo.x << "," << s_posPrimaDelColpo.y << " (unblock " << s_sblocchi << ")";
            s_pallaColpita = nullptr;
            s_kickerColpito = nullptr;
         }
         // R20C (11): the plain release after 3 s MUST still happen. In R20C the safety net above swallowed this branch (both
         // conditions started with «catturata»), so the ball stayed in the kicker for ever, s_pallaColpita was never cleared
         // and ColpoMirato returned at once: that is the 38.7 s pause with only the captive balls on the table.
         if (s_pallaColpita && (int32_t)(s_adesso - s_istanteCattura) >= 3000)
         {
            Kicker* const kick = kc->m_pkicker;
            kick->Kick(kick->m_d.m_orientation, 8.f, 0.f);
            s_sblocchi++;
            PLOGI << "R20C: released with its own Kick the ball the explorer put in the kicker (held more than 3 s), unblock " << s_sblocchi;
            s_pallaColpita = nullptr;
            s_kickerColpito = nullptr;
         }
      }
   }
   // R20B (2): after every targeted hit, did the event of that port start the function? If not, it is counted on the
   // port: a port that never fires is reported by name at the end instead of being silently «not reached».
   if (s_miratoFunc >= 0 && (int32_t)(s_adesso - s_fineColpo) >= 0)
   {
      const bool partita = s_miratoFunc < (int)s_chiamate.size() && s_chiamate[(size_t)s_miratoFunc] > 0;
      if (partita)
         s_portePartite++;
      else if (s_ultimaPorta)
         s_porteMaiPartite[s_ultimaPorta]++;
      s_miratoFunc = -1;
   }

   // R20A: coverage curve, one point every COPERTURA_OGNI seconds of game time
   if ((int32_t)(s_adesso - s_prossimaCurva) >= 0)
   {
      while ((int32_t)(s_adesso - s_prossimaCurva) >= 0)
         s_prossimaCurva += s_coperturaOgniMs;
      s_curva.push_back({ dt, s_statiDistinti });
      s_curvaScript.push_back({ dt, FunzioniEseguite() }); // R20B (A): % of the script executed, same tick of 10 s
      if (s_gruppoAttivo < 0)
         CostruisciGruppi(); // R20C (6): the groups of sister ports follow the functions that run (never while one is at work)
      PLOGI << "R20A: coverage " << s_statiDistinti << " distinct visual states at " << dt / 1000 << " s of game";
      PLOGI << "R20B: script coverage " << s_curvaScript.back().second << "/" << s_funzioni.size()
            << " functions at " << dt / 1000 << " s of game";
   }

   // R20A: end when no NEW visual state appeared for QUIETE seconds of game, or at the MAX cap of game time
   // R20B (F): and also as soon as every REACHABLE script function has been executed
   if (dt >= s_maxMs || TutteRaggiungibili() || (dt >= 30000 && (int32_t)(s_adesso - s_ultimoStatoNuovo) >= (int32_t)s_quieteMs))
   {
      s_fine = true;
      s_secondiReali = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_inizioReale).count();
      PLOGI << "R20A: end, " << dt / 1000 << " s of game in " << s_secondiReali << " s of real time ("
            << (s_secondiReali > 0.0 ? (dt / 1000.0) / s_secondiReali : 0.0) << " x real time), " << s_statiDistinti
            << " distinct visual states, " << s_partite << " games, " << s_eventi.size() << " changes";
      PLOGI << "R20B: script coverage at the end " << FunzioniEseguite() << "/" << s_funzioni.size() << " functions";
      Scrivi();
      if (g_pplayer)
         g_pplayer->SetCloseState(Player::CS_CLOSE_APP);
   }
}

} // namespace RegistroGioco
