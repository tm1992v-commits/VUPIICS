// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// Export2D: saves the fully accumulated static prepass (color + depth) of the playfield view to files, so that a
// 2D runtime can reuse it instead of rendering the static parts. Activated by the VPX_EXPORT2D environment variable
// (value = output folder). Part of the VUPIICS 2D export (not upstream VPX).

#pragma once

#include <filesystem>
#include <vector>
#include <cstdint>

class RenderDevice;
class RenderTarget;
class ModelViewProj;
class PinTable;

namespace Export2D
{
   // True when VPX_EXPORT2D is set (read once)
   bool IsEnabled();

   // Export of a preset group instead of the whole table (VPX_EXPORT2D_GRUPPO, read once): empty = whole table.
   // VPX_EXPORT2D_GRAFICA=0 asks for the parts of the group only, with no bake (default: with graphics).
   const string& GetGroup();
   bool GroupWithGraphics();
   // True when this run IS the graphics bake of the pack of a group: VPX_EXPORT2D_GRUPPO_COTTURA is set (by
   // Export2DGroups::BakeGroup, which starts the steps of the group bake in new runs of this program) or the table in
   // play is the pack of the group (<...>/gruppi/<group>/tavolo). The bake then runs as usual on that table and the
   // final manifest keeps the "gruppo" field.
   bool IsGroupBake();
   // Called at the start of a table session (player.cpp): with a group asked for (and not its own bake), writes the
   // group folder (parts only with VPX_EXPORT2D_GRAFICA=0, else the pack and its graphics bake through
   // Export2DGroups::ExportGroupWithGraphics) and closes the player, with no bake of the whole table. Does nothing
   // otherwise.
   void ExportGroupOnStart(PinTable* table);

   // SHA-256 of a file (hex, lower case); size receives its size in bytes
   string Sha256File(const std::filesystem::path& path, uint64_t& size);

   // Side-by-side measurement for Pinball Editor 2D (VPX_MISURA2D): called after each physics step (logic thread)
   void MeasureStep();
   // Measurement mode: called right before the movers and the ball cycle of each physics step (after the timers): keeps
   // the state of the VPX random generator, written for each ms of a test ("caso"), so a replay makes the same choices
   void MeasureBeforeCycle();
   void MeasureBeforeTimers(); // 2026-12-17: script random state (VBScript Rnd) at the start of the step, before the timers
   // Measurement mode (VPX_MISURA2D set): the physics loop must simulate every millisecond, never skip time forward
   // (anti hung / PhysicsMaxLoops), or the samples of a test jump ~20 ms on heavy tables (2026-12-18)
   bool IsMeasuring();
   const std::filesystem::path& GetOutputFolder();

   // Fingerprints of the parts for the asset register, taken at the start of the session before the script runs
   void SnapshotFingerprints(class PinTable* table);

   // Called from the logic thread when the static prepass accumulation is complete
   void RequestCapture(RenderDevice* rd, RenderTarget* staticPrepass, const ModelViewProj& mvp);

   // Called by the render device after each bgfx::frame() (render thread)
   void OnFrameSubmitted(uint32_t frameIdx);

   // Sprite baking of the moving parts (after the static prepass): each part is rendered alone in each of its states,
   // and the pixels that are in front of the static prepass are saved (cropped) with their state.
   bool ForceDepthWrite();                     // Depth only capture of the parts at rest: transparent parts write depth too
   bool IsBakingSprites();                     // A sprite job is being rendered: only its part is drawn
   bool IsBakingLight();                       // The current sprite job is a light (its bulb buffer is needed)
   bool SkipPart(class IEditable* part);       // True for the parts not drawn while baking a sprite
   void BeforeRender();                        // Logic thread, start of the playfield view render: applies the job state
   // R21M (08/12/2026): the score display source of a table only exists while the table really plays, so it is latched
   // during the bake (called every frame) and the final export writes the band at the top from what was latched.
   void SondaDisplay();
   bool DisplayTrovato(int& w, int& h, bool& seg);
   void AfterDynamics(RenderDevice* rd, RenderTarget* backBuffer); // Logic thread, after the dynamic parts: schedules the readback

   // Color sample for the editor (Screen & Framing panel): the baked static table of a work folder, reduced to
   // maxSide pixels (linear HDR rgb, top row first), then turned to 8 bits RGBA with the picture settings of the export
   bool LoadColorSample(const std::filesystem::path& workFolder, int maxSide, std::vector<float>& rgb, int& width, int& height);
   void TonemapColorSample(const std::vector<float>& rgb, float brightness, float contrast, float saturation, std::vector<uint8_t>& rgba);
}
