// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).
// Export 2D groups: see Export2DGroups.h

#include "core/stdafx.h"
#include "Export2DGroups.h"

#include "core/vpversion.h"
#include "parts/PartGroup.h"
#include "parts/pintable.h"
#include "renderer/Export2D.h"
#include "ui/VPXFileFeedback.h"
#include "utils/JSONSerializer.h"

#include <nlohmann/json.hpp>

#include <ctime>
#include <fstream>
#include <map>
#include <set>

namespace Export2DGroups
{

// The catalog of the preset groups: the one place that says which part types belong to a group. Same for every table.
// The types are the ItemTypeEnum of core/ieditable.h. Note that in VPX a slingshot is a surface (with its slingshot
// animation) and the bumper skirt is part of the bumper, so they travel with those types.
static const vector<Group> s_catalog = {
   { "forma"s, "Table shape: surfaces and rubbers"s, { eItemSurface, eItemRubber } },
   { "rampe"s, "Ramps"s, { eItemRamp } },
   { "molle"s, "Plungers"s, { eItemPlunger } },
   { "mobili"s, "Moving parts: flippers, bumpers, targets, spinners, gates, kickers, triggers"s,
      { eItemFlipper, eItemBumper, eItemHitTarget, eItemSpinner, eItemGate, eItemKicker, eItemTrigger } },
   { "luci"s, "Lights: inserts, flashers and light sequences"s, { eItemLight, eItemFlasher, eItemLightSeq } },
   { "tutto"s, "Whole table: every part but timers and the ball"s, {}, true },
};

const vector<Group>& Catalog()
{
   return s_catalog;
}

vector<string> Names()
{
   vector<string> names;
   names.reserve(s_catalog.size());
   for (const Group& group : s_catalog)
      names.push_back(group.name);
   return names;
}

const Group* Find(const string& groupName)
{
   const string key = lowerCase(groupName);
   for (const Group& group : s_catalog)
      if (key == lowerCase(group.name))
         return &group;
   return nullptr;
}

// Types that are never a part of a group: timers draw nothing and hold no shape, the ball is put by the runtime, the part
// groups travel along as ancestors of their parts (added below), drag points belong to their curve
static bool IsGroupPartType(const ItemTypeEnum type)
{
   return type != eItemTimer && type != eItemBall && type != eItemPartGroup && type != eItemDragPoint && type != eItemCollection && type != eItemTable
      && type != eItemLightCenter;
}

// The parts of a group chosen by their type (the part groups are not chosen: they only travel as ancestors of their parts)
static vector<IEditable*> PartsByType(PinTable* table, const Group& group)
{
   vector<IEditable*> parts;
   for (IEditable* const part : table->GetParts())
   {
      const ItemTypeEnum type = part->GetItemType();
      if (!IsGroupPartType(type))
         continue;
      if (group.everything || std::ranges::find(group.types, type) != group.types.end())
         parts.push_back(part);
   }
   return parts;
}

vector<IEditable*> Parts(PinTable* table, const string& groupName)
{
   vector<IEditable*> parts;
   const Group* const group = Find(groupName);
   if (table == nullptr || group == nullptr)
      return parts;
   std::set<IEditable*> chosen;
   for (IEditable* const part : PartsByType(table, *group))
   {
      chosen.insert(part);
      // The part group ancestors of the chosen parts travel with them (as in PinTable::SavePartsToJSONPack)
      for (PartGroup* parent = part->GetPartGroup(); parent != nullptr; parent = parent->GetPartGroup())
         chosen.insert(parent);
   }
   // Table order (z-order): the parts are written in this order, as the table writes them
   for (IEditable* const part : table->GetParts())
      if (chosen.contains(part))
         parts.push_back(part);
   return parts;
}

bool WritePackageManifest(const std::filesystem::path& folder, const string& originTable, const GroupInfo* group)
{
   nlohmann::json files = nlohmann::json::object();
   std::error_code ec;
   // every file of the package, also in sub folders (tavolo/...): the key is the path relative to the package with '/'
   for (const auto& de : std::filesystem::recursive_directory_iterator(folder, ec))
   {
      if (!de.is_regular_file() || de.path() == folder / "pacchetto.json")
         continue;
      uint64_t size = 0;
      const string sha = Export2D::Sha256File(de.path(), size);
      files[PathToUTF8(de.path().lexically_relative(folder).generic_string())] = { { "byte", size }, { "sha256", sha } };
   }
   char when[32];
   const std::time_t now = std::time(nullptr);
   std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
   nlohmann::json m;
   m["schema"] = "pinball-editor-2d/bake";
   m["versione_schema"] = 1;
   m["creato"] = when;
   const char* const mem = std::getenv("VPX_EXPORT2D_MEMORIA_MB");
   // only the table file name and the program version: never a path of the PC
   m["origine"] = { { "programma", "VPX (export 2D)" }, { "versione", VP_VERSION_STRING_POINTS_FULL }, { "profilo", mem && *mem ? string("memoria ") + mem + " MB" : string("predefinito") },
      { "tavolo", originTable } };
   // the table in the open VPX pack format (sub folder "tavolo"); additive, so schema version 1 stays
   m["tavolo"] = "tavolo";
   // the exported group: additive field, only present when the package holds a group
   if (group != nullptr)
      m["gruppo"] = { { "nome", group->name }, { "con_grafica", group->withGraphics }, { "tavolo_origine", group->originTable }, { "pezzi", group->parts } };
   m["file"] = files;
   std::ofstream f(folder / "pacchetto.json", std::ios::trunc);
   f << m.dump(2) << "\n";
   PLOGI << "Export2D: manifest pacchetto.json with " << files.size() << " files";
   return (bool)f;
}

std::filesystem::path FinalFolder(const std::filesystem::path& tableFile)
{
   if (const char* const v = std::getenv("VPX_EXPORT2D_USCITA"); v && *v)
      return std::filesystem::path(v);
   return tableFile.parent_path() / (tableFile.stem().string() + "_2d");
}

std::filesystem::path GroupFolder(const std::filesystem::path& tableFile, const string& groupName)
{
   return FinalFolder(tableFile) / "gruppi" / groupName;
}

ExportResult ExportGroup(PinTable* table, const string& groupName, const std::filesystem::path& groupFolder, const bool withGraphics)
{
   ExportResult result;
   result.folder = groupFolder;
   const Group* const group = Find(groupName);
   if (table == nullptr || group == nullptr)
   {
      result.error = table == nullptr ? "no table"s : "unknown group '"s + groupName + "'"s;
      PLOGE << "Export2D: group export failed: " << result.error;
      return result;
   }
   const vector<IEditable*> parts = Parts(table, group->name);
   const vector<IEditable*> chosenByType = PartsByType(table, *group);
   if (chosenByType.empty())
   {
      result.error = "the table has no parts in group '"s + group->name + "'"s;
      PLOGE << "Export2D: group export failed: " << result.error;
      return result;
   }
   for (IEditable* const part : parts)
      result.parts.push_back(part->GetName());

   // The group folder is our own output folder for this group: it is written again from scratch
   std::error_code ec;
   std::filesystem::remove_all(groupFolder, ec);
   const std::filesystem::path packFolder = groupFolder / "tavolo";
   std::filesystem::create_directories(packFolder, ec);
   if (ec)
   {
      result.error = "cannot create the folder '"s + PathToUTF8(packFolder) + "'"s;
      PLOGE << "Export2D: group export failed: " << result.error;
      return result;
   }

   VPXFileFeedback feedback;
   // 1. The parts of the group with all their fields (the same writer as the .vpx file) and the assets they name
   //    (materials, images, sounds, fonts, render probes, meshes, the collections with their exported members)
   // The selection is the parts chosen by type: SavePartsToJSONPack adds their part group ancestors itself (and would
   // take every member of a part group given to it)
   if (FAILED(table->SavePartsToJSONPack(packFolder, chosenByType, feedback)))
   {
      result.error = "the pack of the group could not be written"s;
      PLOGE << "Export2D: group export failed: " << result.error;
      return result;
   }

   // 2. The pack written above is a partial pack: it has no table.json, so a table loaded from it would have the
   //    default size (0 x 0) instead of the table it comes from. The table definition of the original table is loaded
   //    in the table of the group and the pack is then written again by the standard writer (table.json, parts,
   //    assets, manifest.json). The script is not carried over: it may drive parts that are not in the group.
   CComObject<PinTable>* groupTable;
   CComObject<PinTable>::CreateInstance(&groupTable);
   groupTable->AddRef();
   bool ok = SUCCEEDED(groupTable->LoadGameFromFilename(packFolder, feedback));
   if (!ok)
      result.error = "the pack of the group could not be loaded back"s;
   if (ok)
   {
      JSONObjectWriter writer(eItemTable, nullptr);
      table->Save(writer, false);
      ok = !writer.HasError();
      if (!ok)
         result.error = "the table definition of the original table could not be written"s;
      else
      {
         nlohmann::ordered_json doc = writer.Json();
         // assets and script are not table properties: the group pack has its own materials and render probes, and no script
         doc.erase("materials");
         doc.erase("renderprobes");
         doc.erase("vbs_script");
         JSONObjectReader reader(doc, eItemTable, nullptr, CURRENT_FILE_FORMAT_VERSION);
         groupTable->Load(reader);
         ok = !reader.HasError();
         if (!ok)
            result.error = "the table definition of the original table could not be read back by the table of the group"s;
      }
   }
   if (ok)
   {
      // Table information: the credits of the table follow its parts
      groupTable->m_tableName = table->m_tableName;
      groupTable->m_author = table->m_author;
      groupTable->m_version = table->m_version;
      groupTable->m_releaseDate = table->m_releaseDate;
      groupTable->m_authorEMail = table->m_authorEMail;
      groupTable->m_webSite = table->m_webSite;
      groupTable->m_blurb = table->m_blurb;
      groupTable->m_description = table->m_description;
      groupTable->m_rules = table->m_rules;
      groupTable->m_customInfo = table->m_customInfo;
      groupTable->m_script_text.clear();
      groupTable->m_original_table_script.clear();
      // The parts are loaded from the pack in file name order: the order of the original table (its z-order, from the
      // back to the front) is given back. MovePartToFront moves a part to the end of the table's list, so the parts are
      // moved from the back one and the list ends in the order of the original table.
      std::map<string, IEditable*> byName;
      for (IEditable* const part : groupTable->GetParts())
         byName[part->GetName()] = part;
      vector<IEditable*> order;
      for (IEditable* const part : parts)
         if (const auto it = byName.find(part->GetName()); it != byName.end())
            order.push_back(it->second);
      if (order.size() == groupTable->GetParts().size())
      {
         for (IEditable* const part : order)
            groupTable->MovePartToFront(part);
      }
      else
         PLOGW << "Export2D: group '" << group->name << "': " << groupTable->GetParts().size() << " parts in the pack, " << order.size() << " of the group found by name";
      // 3. The complete pack: table.json with the table definition of the original table, the parts of the group, no script
      ok = SUCCEEDED(groupTable->SaveToJSON(packFolder, feedback));
      if (!ok)
         result.error = "the complete pack of the group could not be written"s;
   }
   groupTable->Release();

   // 4. The manifest of the group package (pacchetto.json with the "gruppo" field)
   if (ok)
   {
      GroupInfo info;
      info.name = group->name;
      info.withGraphics = withGraphics;
      info.originTable = PathToUTF8(std::filesystem::path(table->m_filename).filename());
      info.parts = result.parts;
      ok = WritePackageManifest(groupFolder, info.originTable, &info);
      if (!ok)
         result.error = "the manifest of the group could not be written"s;
   }
   result.ok = ok;
   if (ok)
      PLOGI << "Export2D: group '" << group->name << "' (" << result.parts.size() << " parts) written to " << PathToUTF8(groupFolder);
   else
      PLOGE << "Export2D: group export failed: " << result.error;
   return result;
}

} // namespace Export2DGroups
