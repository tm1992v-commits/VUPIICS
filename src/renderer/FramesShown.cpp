// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// R21C (08/12/2026): counter of the frames the DISPLAY really shows (see FramesShown.h).
// The code below runs on the render thread, right AFTER the swap of the frame (bgfx::frame): that is the moment in which
// the EGL window surface of the game is certainly current on this thread, so that is where EGL is asked about the
// presentation of a frame. All the attempts and their outcome are written to the log with their values, so a fallback
// to the delivered frames never hides WHY it happened.
#include "core/stdafx.h"

#include "FramesShown.h"

#if defined(__ANDROID__)
   // The function pointers are taken with eglGetProcAddress (never linked): on a device without the extension nothing happens
   #include <EGL/egl.h>
   #include <EGL/eglext.h>
   #include <unistd.h> // gettid()
   #ifndef EGL_TIMESTAMPS_ANDROID
      #define EGL_TIMESTAMPS_ANDROID 0x3430
      #define EGL_DISPLAY_PRESENT_TIME_ANDROID 0x343A
      #define EGL_TIMESTAMP_PENDING_ANDROID EGL_CAST(EGLnsecsANDROID, -2)
      #define EGL_TIMESTAMP_INVALID_ANDROID EGL_CAST(EGLnsecsANDROID, -1)
   #endif
#endif

namespace
{
// Seconds on the monotonic clock, the time base of every sample (few ns per call)
double Secondi()
{
   static const auto t0 = std::chrono::steady_clock::now();
   return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// Ring of the instants of the last frames: the rate is the number of samples of the last second, so it costs nothing
// to add one and only the reading (once per drawn frame for the number on the screen, once per second for the log) walks it.
struct Campioni
{
   static constexpr int N = 512;
   double t[N];
   int scrivi = 0, quanti = 0;
   void Aggiungi(const double quando)
   {
      t[scrivi] = quando;
      scrivi = (scrivi + 1) % N;
      if (quanti < N)
         quanti++;
   }
   double Fps(const double adesso, const double finestra) const
   {
      if (quanti == 0 || finestra <= 0.0)
         return 0.0;
      const int inizio = (scrivi - quanti + N) % N;
      int c = 0;
      for (int i = 0; i < quanti; i++)
         if (adesso - t[(inizio + i) % N] < finestra)
            c++;
      return (double)c / finestra;
   }
};

bool s_acceso = false;
bool s_daDisplay = false; // the shown frames are confirmed by the display (EGL frame timestamps)
bool s_registrato = false;
bool s_eglTentato = false; // has the first attempt to get the EGL surface already been made?
bool s_eglEstensione = false;
Campioni s_consegnati, s_mostrati, s_scartati, s_sconosciuti;
const char* s_motivoRipiego = "non ancora provato"; // replaced by the real reason at the first attempt (never left as is)

#if defined(__ANDROID__)
using PFN_GetNextFrameId = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLuint64KHR*);
using PFN_GetFrameTimestamps = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLuint64KHR, EGLint, const EGLint*, EGLnsecsANDROID*);
using PFN_GetFrameTimestampSupported = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint);
PFN_GetNextFrameId s_getNextFrameId = nullptr;
PFN_GetFrameTimestamps s_getFrameTimestamps = nullptr;
PFN_GetFrameTimestampSupported s_getFrameTimestampSupported = nullptr;
EGLDisplay s_dpy = EGL_NO_DISPLAY;
EGLSurface s_surf = EGL_NO_SURFACE;
// Frames handed to the display whose presentation we still have to learn (at most a handful: they are resolved 2 frames later)
constexpr int MAX_ATTESE = 16;
struct Attesa
{
   EGLuint64KHR id = 0;
   int fotogrammi = 0;
};
Attesa s_attese[MAX_ATTESE];
int s_nAttese = 0;
// Errors that are NOT EGL_BAD_ACCESS, one after the other: only these mean that the extension stopped working
int s_erroriDiFila = 0;
constexpr int MAX_ERRORI_DIFILA = 120;

bool ContieneEstensione(const char* const lista, const char* const nome)
{
   if (lista == nullptr || nome == nullptr)
      return false;
   const size_t n = strlen(nome);
   for (const char* p = lista; (p = strstr(p, nome)) != nullptr; p += n)
      if ((p == lista || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
         return true;
   return false;
}

// Leaving (A) for the fallback is a decision, so it is written: reason, the eglGetError() code read right after the call
// that failed, the frame id at fault and how many frames were waiting.
void EglRinuncia(const char* const motivo, const EGLuint64KHR id, const EGLint errore)
{
   PLOGW << "Play2D: fotogrammi mostrati, (A) EGL lascia il posto al ripiego: " << motivo << ", eglGetError 0x" << std::hex << errore
         << std::dec << ", id fotogramma " << (unsigned long long)id << ", fotogrammi in attesa " << s_nAttese;
   s_daDisplay = false;
   s_motivoRipiego = motivo;
   s_nAttese = 0;
   s_erroriDiFila = 0;
}

// The EGL surface of the game, asked once, right after a successful swap: at that moment the EGL context and its window
// surface are current on this thread (the one that calls bgfx::frame, since VPX calls bgfx::renderFrame() on it before
// bgfx::init and all the drawing of Play2D happens here too). Confirmed on the Redmi on 08/12: display and surface there.
bool EglPrepara()
{
   s_dpy = eglGetCurrentDisplay();
   s_surf = eglGetCurrentSurface(EGL_DRAW);
   if (s_dpy == EGL_NO_DISPLAY || s_surf == EGL_NO_SURFACE)
   {
      s_motivoRipiego = "nessuna superficie EGL corrente sul filo del disegno, anche dopo lo scambio dei buffer";
      return false;
   }
   const char* const estensioni = eglQueryString(s_dpy, EGL_EXTENSIONS);
   s_eglEstensione = ContieneEstensione(estensioni, "EGL_ANDROID_get_frame_timestamps");
   if (!s_eglEstensione)
   {
      s_motivoRipiego = "estensione EGL_ANDROID_get_frame_timestamps assente nella lista del display";
      return false;
   }
   s_getNextFrameId = (PFN_GetNextFrameId)eglGetProcAddress("eglGetNextFrameIdANDROID");
   s_getFrameTimestamps = (PFN_GetFrameTimestamps)eglGetProcAddress("eglGetFrameTimestampsANDROID");
   s_getFrameTimestampSupported = (PFN_GetFrameTimestampSupported)eglGetProcAddress("eglGetFrameTimestampSupportedANDROID");
   if (s_getNextFrameId == nullptr || s_getFrameTimestamps == nullptr || s_getFrameTimestampSupported == nullptr)
   {
      s_motivoRipiego = "funzioni EGL_ANDROID_get_frame_timestamps non restituite da eglGetProcAddress";
      return false;
   }
   if (s_getFrameTimestampSupported(s_dpy, s_surf, EGL_DISPLAY_PRESENT_TIME_ANDROID) != EGL_TRUE)
   {
      s_motivoRipiego = "eglGetFrameTimestampSupportedANDROID dice che il tempo di presentazione non e' supportato da questa superficie";
      return false;
   }
   if (eglSurfaceAttrib(s_dpy, s_surf, EGL_TIMESTAMPS_ANDROID, EGL_TRUE) != EGL_TRUE)
   {
      s_motivoRipiego = "eglSurfaceAttrib(EGL_TIMESTAMPS_ANDROID, EGL_TRUE) rifiutato dalla superficie";
      return false;
   }
   return true;
}

// Thread id of the caller: it is what tells whether the present (and so this code) runs on the thread we think
long FiloCorrente()
{
   return (long)gettid();
}
#else
long FiloCorrente()
{
   return (long)std::hash<std::thread::id> {}(std::this_thread::get_id());
}
#endif

// ONE line with the outcome of the first attempt and the values it was decided on: display, surface, thread, extension.
// Written at the first attempt itself (not before), so it can never show the default text instead of the real reason.
void LogPrimoTentativo()
{
#if defined(__ANDROID__)
   PLOGI << "Play2D: fotogrammi mostrati, primo tentativo dei tempi di presentazione EGL (filo " << FiloCorrente() << "): display "
         << (s_dpy == EGL_NO_DISPLAY ? "nessuno" : "ottenuto") << " " << (const void*)s_dpy << ", superficie "
         << (s_surf == EGL_NO_SURFACE ? "nessuna" : "ottenuta") << " " << (const void*)s_surf << ", estensione EGL_ANDROID_get_frame_timestamps "
         << (s_eglEstensione ? "presente" : "assente") << " -> " << (s_daDisplay ? "ACCESO (fonte display)" : (string("RIPIEGO: ") + s_motivoRipiego));
#else
   PLOGI << "Play2D: fotogrammi mostrati, primo tentativo (filo " << FiloCorrente() << "): questo sistema non ha EGL_ANDROID_get_frame_timestamps -> RIPIEGO: "
         << s_motivoRipiego;
#endif
}
} // namespace

void FramesShown::SetEnabled(const bool on)
{
   s_acceso = on;
}

bool FramesShown::IsEnabled()
{
   return s_acceso;
}

// Called right AFTER the swap of a presented frame (RenderDevice::SubmitAndFlipFrame, after bgfx::frame when present):
// the frame just handed to the display is counted as delivered, its presentation is asked to the display, and the id of
// the NEXT frame is taken for the next turn.
void FramesShown::FrameDelivered()
{
   if (!s_acceso)
      return;
   const double adesso = Secondi();
   s_consegnati.Aggiungi(adesso);
#if defined(__ANDROID__)
   if (!s_eglTentato)
   {
      s_eglTentato = true;
      s_daDisplay = EglPrepara();
      LogPrimoTentativo();
   }
   if (s_daDisplay)
   {
      // 1. The frames handed some frames ago: a present time means the phone showed them, an INVALID one means it dropped
      //    them, and EGL_BAD_ACCESS means the id has gone out of the history EGL keeps, so that frame cannot be known.
      for (int i = 0; i < s_nAttese;)
      {
         Attesa& a = s_attese[i];
         a.fotogrammi++;
         const EGLint nome[1] = { EGL_DISPLAY_PRESENT_TIME_ANDROID };
         EGLnsecsANDROID valore[1] = { EGL_TIMESTAMP_INVALID_ANDROID };
         const bool letto = s_getFrameTimestamps(s_dpy, s_surf, a.id, 1, nome, valore) == EGL_TRUE;
         const EGLint errore = letto ? (EGLint)EGL_SUCCESS : eglGetError(); // read ONCE, right after the call that failed (this clears it)
         bool togli = false;
         if (letto)
         {
            s_erroriDiFila = 0;
            if (valore[0] == EGL_TIMESTAMP_PENDING_ANDROID)
            {
               if (a.fotogrammi >= 12) // not decided even after 12 frames: we will not know any more
               {
                  s_sconosciuti.Aggiungi(adesso);
                  togli = true;
               }
            }
            else
            {
               if (valore[0] >= 0)
                  s_mostrati.Aggiungi(adesso); // the phone put this very frame on the screen
               else
                  s_scartati.Aggiungi(adesso); // EGL_TIMESTAMP_INVALID: the compositor dropped it
               togli = true;
            }
         }
         else
         {
            // This frame cannot be known any more. Per the EGL_ANDROID_get_frame_timestamps specification the function
            // fails with EGL_BAD_ACCESS when the frame id has gone out of the history it keeps, and with EGL_BAD_PARAMETER
            // when the id is not valid (a frame that never reached the display): it is NOT the extension breaking. Forget
            // this one frame (counted as unknown, neither shown nor dropped) and go on.
            s_sconosciuti.Aggiungi(adesso);
            togli = true;
            if (errore == EGL_BAD_ACCESS || errore == EGL_BAD_PARAMETER || errore == EGL_SUCCESS)
               s_erroriDiFila = 0;
            else if (++s_erroriDiFila >= MAX_ERRORI_DIFILA)
               EglRinuncia("eglGetFrameTimestampsANDROID fallisce con errori diversi da EGL_BAD_ACCESS", a.id, errore);
         }
         if (togli)
         {
            s_attese[i] = s_attese[s_nAttese - 1];
            s_nAttese--;
            continue;
         }
         i++;
      }
      // 2. The id EGL will give to the next swap on this surface (one swap per presented bgfx::frame)
      if (s_daDisplay)
      {
         EGLuint64KHR id = 0;
         if (s_getNextFrameId(s_dpy, s_surf, &id) == EGL_TRUE)
         {
            s_erroriDiFila = 0;
            if (s_nAttese < MAX_ATTESE)
               s_attese[s_nAttese++] = { id, 0 };
         }
         else if (const EGLint errore = eglGetError(); errore != EGL_SUCCESS)
         {
            if (++s_erroriDiFila >= MAX_ERRORI_DIFILA)
               EglRinuncia("eglGetNextFrameIdANDROID fallisce con errori ripetuti", id, errore);
         }
      }
   }
   if (s_daDisplay)
   {
      LogOnce();
      return;
   }
#else
   if (!s_eglTentato)
   {
      s_eglTentato = true;
      s_motivoRipiego = "questo sistema non ha EGL_ANDROID_get_frame_timestamps (Linux, Windows, PC, Raspberry): conto i fotogrammi consegnati al display";
      LogPrimoTentativo();
   }
#endif
   // Fallback: without a word from the display, the frames handed to it are the best we know (and the source says so)
   s_mostrati.Aggiungi(adesso);
   LogOnce();
}

bool FramesShown::FromDisplay()
{
   return s_daDisplay;
}

const char* FramesShown::SourceName()
{
   return s_daDisplay ? "display" : "consegnati";
}

double FramesShown::ShownFps()
{
   return s_acceso ? s_mostrati.Fps(Secondi(), 1.0) : 0.0;
}

double FramesShown::DroppedFps()
{
   return s_acceso ? s_scartati.Fps(Secondi(), 1.0) : 0.0;
}

double FramesShown::UnknownFps()
{
   return s_acceso ? s_sconosciuti.Fps(Secondi(), 1.0) : 0.0;
}

double FramesShown::DeliveredFps()
{
   return s_acceso ? s_consegnati.Fps(Secondi(), 1.0) : 0.0;
}

void FramesShown::LogOnce()
{
   // Only after the first attempt: before it there is nothing true to say (the reason of a fallback is known only then)
   if (!s_acceso || s_registrato || !s_eglTentato)
      return;
   s_registrato = true;
   if (s_daDisplay)
      PLOGI << "Play2D: contatore dei fotogrammi MOSTRATI dal display acceso (EGL_ANDROID_get_frame_timestamps: tempi di presentazione di SurfaceFlinger)";
   else
      PLOGI << "Play2D: contatore dei fotogrammi MOSTRATI in ripiego sui fotogrammi CONSEGNATI al display (" << s_motivoRipiego << ")";
}
