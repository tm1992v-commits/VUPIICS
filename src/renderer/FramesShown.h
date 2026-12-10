// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// R21C (08/12/2026): how many frames the DISPLAY really shows, not how many the game draws.
// The counter of Play2D used to count its own draw calls, so on the Redmi of 07/12 it said 60 while the phone
// (SurfaceFlinger, dumpsys SurfaceFlinger --latency) was showing 30. This is the small counter that the render loop
// feeds at the very moment a frame is handed to the display, and that Play2D reads for the number on the screen and for
// the proof register.
//   . primary source (Android, Android 11+): EGL_ANDROID_get_frame_timestamps. Before each present the id of the next
//     frame is asked to EGL (eglGetNextFrameIdANDROID), and a few frames later the presentation timestamp of that exact
//     frame is read (eglGetFrameTimestampsANDROID): a frame with a present time was shown, a frame whose present time
//     stays absent is one the compositor dropped. These are the timings of SurfaceFlinger itself.
//   . fallback (every other case, and everywhere the extension is missing): the frames handed to the display
//     ('consegnati'), which is what we can know without the platform. The source is declared, so the log never lies.
// With the counter off (ShowFPS = 0 and Play2DDiagnostica = 0) nothing is collected: one test on a boolean per frame.
#pragma once

class FramesShown
{
public:
   // Turned on once, at load, from the table settings: [Player] ShowFPS or [Player] Play2DDiagnostica
   static void SetEnabled(const bool on);
   static bool IsEnabled();

   // Called by the render loop for every frame handed to the display, right before the swap
   static void FrameDelivered();

   // True when the number comes from the display (EGL frame timestamps), false when it is the delivered frames
   static bool FromDisplay();
   // "display" or "consegnati": written in the proof register so the number can be trusted for what it is
   static const char* SourceName();

   // Frames per second over the last second: shown (confirmed by the display), dropped by the compositor, not knowable
   // (frame gone out of the history EGL keeps) and delivered (handed to the display)
   static double ShownFps();
   static double DroppedFps();
   static double UnknownFps();
   static double DeliveredFps();

   // One line in the log, once, the first time the counter is used: which source, and why if it is the fallback
   static void LogOnce();
};
