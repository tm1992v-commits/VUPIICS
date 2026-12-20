// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// Export 2D groups: a preset group is a set of part types of a table (the table shape, the ramps, the plungers, the
// moving parts, the lights, or the whole table) exported on its own as a regular VPZ pack of the table format (all the
// fields of the .vpx file), so that it can be read by the Pinball Editor 2D and by the part library of this program.
// One catalog for every table (no per table rule).
// Folder layout of an exported group (<table>_2d/gruppi/<group>/):
//   pacchetto.json   manifest (schema "pinball-editor-2d/bake", version 1) with the additive "gruppo" field and the
//                    SHA-256 of every file of the folder
//   tavolo/          the VPZ pack of the group: table.json, parts/, materials/, images/, sounds/, fonts/, meshes/,
//                    collections/, manifest.json (no table script)
//   play2d.json, fondo.png, editor2d.json, ...   with graphics only: the standard Export 2D bake of the pack of the
//                    group (the pack itself is the table of the bake, baked in its own work folder)

#pragma once

#include "core/ieditable.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

class PinTable;

namespace Export2DGroups
{
   // A preset group: its name (key and folder name of the exported group), a short title and a one line explanation
   // for the menu/panel, and the part types it holds. "tutto" (everything) holds every part type but the ones a group
   // never takes: timers, the ball and the part groups (a part group travels with its parts, see Parts()).
   struct Group
   {
      string name;
      string title;       // short name for the menu/panel (English, simple)
      string description; // one line explanation for the menu/panel (English, simple)
      vector<ItemTypeEnum> types;
      bool everything = false; // true for the group holding every part type
   };

   // The catalog of the groups: the one place that says which part types belong to a group. Same for every table.
   const vector<Group>& Catalog();
   // Names of the groups, in catalog order (for a menu and for the folder name)
   vector<string> Names();
   // Group of the catalog by name (case insensitive), nullptr when the name is not in the catalog
   const Group* Find(const string& groupName);
   // The parts of a group: every part of the table whose type is in the group, plus the part group ancestors of those
   // parts (the same rule as PinTable::SavePartsToJSONPack, so the parts keep their authored groups). Timers and balls are
   // never part of a group. The order is the table's own order (z-order).
   vector<IEditable*> Parts(PinTable* table, const string& groupName);

   // What pacchetto.json says about an exported group: the additive "gruppo" field (the schema version stays 1)
   struct GroupInfo
   {
      string name;               // group name of the catalog
      bool withGraphics = false; // true when the graphics of the group were baked too ("con_grafica")
      string originTable;        // file name of the table the group comes from (never a path of the PC)
      vector<string> parts;      // names of the exported parts
   };

   // Writes pacchetto.json in the given folder: the manifest with the SHA-256 and the size of every file of the folder
   // (sub folders included, pacchetto.json excluded). group == nullptr for the export of a whole table; otherwise the
   // additive "gruppo" field describes the exported group.
   bool WritePackageManifest(const std::filesystem::path& folder, const string& originTable, const GroupInfo* group);

   // Result of the export of a group: what was written, for the log and the tests
   struct ExportResult
   {
      bool ok = false;
      string error;                 // why it failed (empty when ok)
      std::filesystem::path folder; // the group folder written
      vector<string> parts;         // names of the exported parts
   };

   // The final folder of the 2D export of a table: VPX_EXPORT2D_USCITA when set, else <table>_2d next to the table
   std::filesystem::path FinalFolder(const std::filesystem::path& tableFile);
   // The folder of a group: <final folder>/gruppi/<group name>
   std::filesystem::path GroupFolder(const std::filesystem::path& tableFile, const string& groupName);
   // The work folder of the 2D bake of a group (fondo.json, sprites, registro.json): <work folder>/gruppi/<group name>,
   // where the work folder is VPX_EXPORT2D when set, else <table>_2d_lavoro next to the table. Kept apart from the work
   // folder of the whole table: the asset register of the group is its own.
   std::filesystem::path GroupWorkFolder(const std::filesystem::path& tableFile, const string& groupName);
   // True when the given table file is the pack of the group as ExportGroup writes it (<final folder>/gruppi/<group>/
   // tavolo): the 2D export of this pack is the graphics bake of the group, not another export of the group itself
   bool IsGroupPackFolder(const std::filesystem::path& tableFile, const string& groupName);

   // Writes the group folder of a table:
   //  - tavolo/        the VPZ pack of the group: its parts with all their fields and the assets they name
   //                   (PinTable::SavePartsToJSONPack), completed by the table definition of the original table, written
   //                   and read back by the standard pack writer/loader (PinTable::SaveToJSON), without script
   //  - pacchetto.json the manifest with the "gruppo" field (withGraphics -> "con_grafica") and the SHA-256 of every file
   // The baked graphics of the group, when asked for, are added by ExportGroupWithGraphics below, which runs the standard
   // Export 2D bake (steps tutti and esporta) on the pack and rewrites the manifest once the images are in the folder.
   ExportResult ExportGroup(PinTable* table, const string& groupName, const std::filesystem::path& groupFolder, bool withGraphics);

   // Reads the additive "gruppo" field of pacchetto.json in the given folder (as ExportGroup writes it): false when there
   // is no manifest, no "gruppo" field or it is not readable
   bool ReadGroupInfo(const std::filesystem::path& folder, GroupInfo& info);

   // Runs the graphics bake of an exported group: two new runs of this same program on the pack of the group (the
   // standard Export 2D pipeline: step "tutti", then step "esporta"), with GroupWorkFolder as work folder and the group
   // folder as final folder. The options of the current command line that choose the settings and the view (-PrefPath,
   // -Ini, -TableIni) are passed on, so the group is framed like the table it comes from. The work folder is written
   // again from scratch. Returns false and sets error when a run fails or the group folder is not complete.
   // bakeOptions: empty = the options of the current command line (-PrefPath, -Ini, -TableIni); otherwise these
   // options are passed to the bake runs instead (the editor panel passes the flat top-down profile of the whole table
   // export for the Pinball Editor 2D).
   bool BakeGroup(const std::filesystem::path& tableFile, const string& groupName, const std::filesystem::path& groupFolder, string& error,
      const std::vector<std::string>& bakeOptions = {});
   // The export of a group with graphics: ExportGroup (manifest "con_grafica": true) then BakeGroup. When the bake
   // fails the group folder is removed (no half-written group) and result.ok is false.
   // bakeOptions: options of the bake runs (as -PrefPath, -Ini, ...); empty = the options of the current command line.
   // The editor panel passes the profile generated from the saved Screen & Framing settings with the flat top-down view
   // of the whole table export for the Pinball Editor 2D, so the Pinball Editor 2D reads the group bake.
   ExportResult ExportGroupWithGraphics(PinTable* table, const string& groupName, const std::filesystem::path& groupFolder,
      const std::vector<std::string>& bakeOptions = {});

   // ---- "Convert to 2D" panel of the live editor ----
   // The panel chooses a preset group of the catalog and whether the graphics of the group are baked too. The choice
   // and the action live here, away from the drawing code, so the test checks them without a window.
   struct ConvertChoice
   {
      string groupName = "tutto"; // the whole table by default
      bool withGraphics = true;   // with the graphics bake by default
   };

   // What the Convert button will do: the group and where it is written, or why the choice can not run
   struct ConvertPlan
   {
      bool ok = false;
      string error;
      string groupName; // catalog name of the group (same case as the catalog)
      bool withGraphics = false;
      std::filesystem::path folder; // <final folder>/gruppi/<group>
   };
   // Checks the choice (known group, table file present) and tells the folder of the group
   ConvertPlan PlanConvertTo2D(const std::filesystem::path& tableFile, const ConvertChoice& choice);

   // The two functions the Convert button may call: ExportGroup (without graphics) and ExportGroupWithGraphics (with
   // graphics). Given to RunConvertTo2D as parameters so a test sees which one is called and with which values, without
   // starting the bake processes.
   struct ConvertTo2DFunctions
   {
      std::function<ExportResult(PinTable*, const string&, const std::filesystem::path&, bool)> exportGroup;
      std::function<ExportResult(PinTable*, const string&, const std::filesystem::path&, const std::vector<std::string>&)> exportWithGraphics;
   };
   // The real functions used by the editor panel
   ConvertTo2DFunctions DefaultConvertTo2DFunctions();
   // Runs the choice of the panel on the open table: with graphics -> exportWithGraphics (the same function of the
   // -Export2DGroup command line), without graphics -> exportGroup. The folder is GroupFolder(table name, group).
   ExportResult RunConvertTo2D(PinTable* table, const ConvertChoice& choice, const std::vector<std::string>& bakeOptions, const ConvertTo2DFunctions& functions);
}
