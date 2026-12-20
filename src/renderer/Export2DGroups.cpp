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

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <string>

#ifdef __linux__
#include <unistd.h>
#endif

#if defined(__STANDALONE__) && ((defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32))
// The command line of this program (core/AppCommands.cpp): the options that choose the settings and the view of the
// bake of a group are passed on to the runs that do the bake
extern int g_argc;
extern const char **g_argv;
#endif

namespace Export2DGroups
{

// The catalog of the preset groups: the one place that says which part types belong to a group. Same for every table.
// The types are the ItemTypeEnum of core/ieditable.h. Note that in VPX a slingshot is a surface (with its slingshot
// animation) and the bumper skirt is part of the bumper, so they travel with those types.
static const vector<Group> s_catalog = {
   { "forma"s, "Table shape"s, "The table itself: walls, slingshots and rubbers."s, { eItemSurface, eItemRubber } },
   { "rampe"s, "Ramps"s, "The ramps."s, { eItemRamp } },
   { "molle"s, "Plungers"s, "The plungers (the springs that shoot the ball)."s, { eItemPlunger } },
   { "mobili"s, "Moving parts"s, "Flippers, bumpers, targets, spinners, gates, kickers and triggers."s,
      { eItemFlipper, eItemBumper, eItemHitTarget, eItemSpinner, eItemGate, eItemKicker, eItemTrigger } },
   { "luci"s, "Lights"s, "Lamps, flashers and light sequences."s, { eItemLight, eItemFlasher, eItemLightSeq } },
   { "tutto"s, "Whole table"s, "Every part of the table (timers and the ball are not included)."s, {}, true },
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

bool ReadGroupInfo(const std::filesystem::path& folder, GroupInfo& info)
{
   std::ifstream f(folder / "pacchetto.json");
   if (!f)
      return false;
   const nlohmann::json m = nlohmann::json::parse(f, nullptr, false);
   if (!m.is_object() || !m.contains("gruppo") || !m["gruppo"].is_object())
      return false;
   const nlohmann::json& g = m["gruppo"];
   info = GroupInfo();
   info.name = g.value("nome", ""s);
   info.withGraphics = g.value("con_grafica", false);
   info.originTable = g.value("tavolo_origine", ""s);
   if (g.contains("pezzi") && g["pezzi"].is_array())
      for (const nlohmann::json& p : g["pezzi"])
         if (p.is_string())
            info.parts.push_back(p.get<string>());
   return true;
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

std::filesystem::path GroupWorkFolder(const std::filesystem::path& tableFile, const string& groupName)
{
   // The work folder of the table: VPX_EXPORT2D when set (as the Export 2D menu and the scripts give it), else the
   // standard <table>_2d_lavoro next to the table. The groups have their own sub folder: the asset register of a group
   // is never the one of the whole table.
   std::filesystem::path work;
   if (const char* const v = std::getenv("VPX_EXPORT2D"); v && *v)
      work = std::filesystem::path(v);
   else
      work = tableFile.parent_path() / (tableFile.stem().string() + "_2d_lavoro");
   return work / "gruppi" / groupName;
}

bool IsGroupPackFolder(const std::filesystem::path& tableFile, const string& groupName)
{
   // The pack of a group is <final folder>/gruppi/<group>/tavolo: when the table in play is this pack, the 2D export is
   // the bake of the group itself
   if (tableFile.empty() || groupName.empty())
      return false;
   std::error_code ec;
   const std::filesystem::path abs = std::filesystem::weakly_canonical(tableFile, ec);
   if (ec)
      return false;
   const std::filesystem::path folder = abs.parent_path();
   return lowerCase(abs.filename().string()) == "tavolo"s && lowerCase(folder.filename().string()) == lowerCase(groupName)
      && lowerCase(folder.parent_path().filename().string()) == "gruppi"s;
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

// Path of this program: the steps of the bake of a group run in new runs of the same program, as the Export 2D menu does
// with the table. Empty when it can not be told.
static std::filesystem::path SelfProgram()
{
#if defined(_MSC_VER) || defined(__MINGW32__)
   wchar_t buffer[4096];
   const DWORD length = GetModuleFileNameW(nullptr, buffer, (DWORD)std::size(buffer));
   if (length > 0 && length < std::size(buffer))
      return std::filesystem::path(buffer);
#elif defined(__linux__)
   char buffer[4096];
   const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
   if (length > 0)
   {
      buffer[length] = '\0';
      return std::filesystem::path(string(buffer, (size_t)length));
   }
#else
   (void)0;
#endif
   return {};
}

// Options of the current command line that choose the settings and the view of the bake (-PrefPath, -Ini, -TableIni):
// passed on to the runs of the group bake, so the group is framed and tonemapped like the table it comes from
static vector<string> ForwardedOptions()
{
   vector<string> args;
#if defined(__STANDALONE__) && ((defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32))
   for (int i = 1; i + 1 < g_argc; i++)
   {
      const string opt = lowerCase(g_argv[i]);
      if (opt == "-prefpath"s || opt == "/prefpath"s || opt == "-ini"s || opt == "/ini"s || opt == "-tableini"s || opt == "/tableini"s)
      {
         args.push_back(g_argv[i]);
         args.push_back(g_argv[i + 1]);
         i++;
      }
   }
#endif
   return args;
}

// One step of the 2D export of a group (tutti or esporta) in a new run of this program on the pack of the group, with
// the work folder and the final folder of the group and the group bake marker. True when the run ends with exit code 0
// within the time limit.
static bool RunBakeStep(const std::filesystem::path& program, const vector<string>& forwarded, const std::filesystem::path& packFolder,
   const std::filesystem::path& workFolder, const std::filesystem::path& groupFolder, const string& groupName, const char* const step, string& error)
{
   vector<string> args;
   args.push_back(PathToUTF8(program));
   for (const string& arg : forwarded)
      args.push_back(arg);
   args.push_back("-Play"s);
   args.push_back(PathToUTF8(packFolder));
   vector<const char*> argv;
   argv.reserve(args.size() + 1);
   for (const string& arg : args)
      argv.push_back(arg.c_str());
   argv.push_back(nullptr);

   SDL_Environment* const env = SDL_CreateEnvironment(true);
   if (env == nullptr)
   {
      error = "cannot build the environment of the group bake: "s + SDL_GetError();
      return false;
   }
   SDL_SetEnvironmentVariable(env, "VPX_EXPORT2D", PathToUTF8(workFolder).c_str(), true);
   SDL_SetEnvironmentVariable(env, "VPX_EXPORT2D_PASSO", step, true);
   SDL_SetEnvironmentVariable(env, "VPX_EXPORT2D_USCITA", PathToUTF8(groupFolder).c_str(), true);
   SDL_SetEnvironmentVariable(env, "VPX_EXPORT2D_GRUPPO", groupName.c_str(), true);
   SDL_SetEnvironmentVariable(env, "VPX_EXPORT2D_GRUPPO_COTTURA", "1", true);

   std::string commandLine;
   for (const char* const arg : argv)
      if (arg)
         commandLine += (commandLine.empty() ? ""s : " "s) + arg;
   PLOGI << "Export2D: group '" << groupName << "': step " << step << " in a new run: " << commandLine;

   const SDL_PropertiesID props = SDL_CreateProperties();
   SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
   SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env);
   const string workingDir = PathToUTF8(program.parent_path());
   if (!workingDir.empty())
      SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, workingDir.c_str());
   SDL_Process* const process = SDL_CreateProcessWithProperties(props);
   SDL_DestroyProperties(props);
   if (process == nullptr)
   {
      error = "cannot start the step '"s + step + "' of the group bake: "s + SDL_GetError();
      SDL_DestroyEnvironment(env);
      return false;
   }
   constexpr uint64_t timeLimitMs = 1800ull * 1000ull; // same limit as the Export 2D menu (30 minutes)
   const uint64_t start = SDL_GetTicks();
   int exitCode = -1;
   bool done = false;
   while (!(done = SDL_WaitProcess(process, false, &exitCode)))
   {
      if (SDL_GetTicks() - start > timeLimitMs)
      {
         SDL_KillProcess(process, true);
         error = "the step '"s + step + "' of the group bake took more than 30 minutes";
         break;
      }
      SDL_Delay(100);
   }
   SDL_DestroyProcess(process);
   SDL_DestroyEnvironment(env);
   if (!done)
      return false;
   if (exitCode != 0)
   {
      error = "the step '"s + step + "' of the group bake failed (exit code "s + std::to_string(exitCode) + ")"s;
      return false;
   }
   return true;
}

bool BakeGroup(const std::filesystem::path& tableFile, const string& groupName, const std::filesystem::path& groupFolder, string& error,
   const std::vector<std::string>& bakeOptions)
{
   const std::filesystem::path packFolder = groupFolder / "tavolo";
   if (!std::filesystem::exists(packFolder / "table.json"))
   {
      error = "the pack of the group is missing: '"s + PathToUTF8(packFolder) + "'"s;
      return false;
   }
   const std::filesystem::path program = SelfProgram();
   if (program.empty())
   {
      error = "the path of this program is unknown: the bake of the group can not be started"s;
      return false;
   }
   // The work folder of the bake of the group is written again from scratch: the asset register of an older export of
   // the group is never kept
   const std::filesystem::path workFolder = GroupWorkFolder(tableFile, groupName);
   std::error_code ec;
   std::filesystem::remove_all(workFolder, ec);
   std::filesystem::create_directories(workFolder, ec);
   if (ec)
   {
      error = "cannot create the work folder '"s + PathToUTF8(workFolder) + "'"s;
      return false;
   }
   const vector<string> forwarded = bakeOptions.empty() ? ForwardedOptions() : bakeOptions;
   if (!RunBakeStep(program, forwarded, packFolder, workFolder, groupFolder, groupName, "tutti", error))
      return false;
   if (!std::filesystem::exists(workFolder / "registro.json"))
   {
      error = "the step 'tutti' of the group bake wrote no asset register in '"s + PathToUTF8(workFolder) + "'"s;
      return false;
   }
   if (!RunBakeStep(program, forwarded, packFolder, workFolder, groupFolder, groupName, "esporta", error))
      return false;
   // What the graphics bake of the group must leave in its folder
   for (const char* const file : { "play2d.json", "fondo.png", "editor2d.json", "pacchetto.json" })
      if (!std::filesystem::exists(groupFolder / file))
      {
         error = "the graphics bake of the group wrote no "s + file + " in '"s + PathToUTF8(groupFolder) + "'"s;
         return false;
      }
   return true;
}

ExportResult ExportGroupWithGraphics(PinTable* table, const string& groupName, const std::filesystem::path& groupFolder,
   const std::vector<std::string>& bakeOptions)
{
   ExportResult result = ExportGroup(table, groupName, groupFolder, true);
   if (!result.ok)
      return result;
   string error;
   if (!BakeGroup(table->m_filename, groupName, groupFolder, error, bakeOptions))
   {
      // No half-written group: the folder is removed, as when the export of the pack fails
      std::error_code ec;
      std::filesystem::remove_all(groupFolder, ec);
      result.ok = false;
      result.error = error;
      PLOGE << "Export2D: group '" << groupName << "' graphics bake failed: " << error;
      return result;
   }
   PLOGI << "Export2D: group '" << groupName << "' baked with graphics in " << PathToUTF8(groupFolder);
   return result;
}

ConvertPlan PlanConvertTo2D(const std::filesystem::path& tableFile, const ConvertChoice& choice)
{
   ConvertPlan plan;
   const Group* const group = Find(choice.groupName);
   if (group == nullptr)
   {
      plan.error = "unknown group '"s + choice.groupName + "'"s;
      return plan;
   }
   if (tableFile.empty())
   {
      plan.error = "the table has no file: save it first"s;
      return plan;
   }
   plan.groupName = group->name;
   plan.withGraphics = choice.withGraphics;
   plan.folder = GroupFolder(tableFile, group->name);
   plan.ok = true;
   return plan;
}

ConvertTo2DFunctions DefaultConvertTo2DFunctions()
{
   ConvertTo2DFunctions functions;
   functions.exportGroup = [](PinTable* table, const string& groupName, const std::filesystem::path& groupFolder, const bool withGraphics)
   {
      return ExportGroup(table, groupName, groupFolder, withGraphics);
   };
   functions.exportWithGraphics = [](PinTable* table, const string& groupName, const std::filesystem::path& groupFolder, const std::vector<string>& bakeOptions)
   {
      return ExportGroupWithGraphics(table, groupName, groupFolder, bakeOptions);
   };
   return functions;
}

ExportResult RunConvertTo2D(PinTable* table, const ConvertChoice& choice, const std::vector<string>& bakeOptions, const ConvertTo2DFunctions& functions)
{
   ExportResult result;
   if (table == nullptr)
   {
      result.error = "no table"s;
      PLOGE << "Export2D: convert to 2D failed: " << result.error;
      return result;
   }
   const ConvertPlan plan = PlanConvertTo2D(table->m_filename, choice);
   result.folder = plan.folder;
   if (!plan.ok)
   {
      result.error = plan.error;
      PLOGE << "Export2D: convert to 2D failed: " << result.error;
      return result;
   }
   // The same functions of the -Export2DGroup command line: with graphics exports the pack and bakes the graphics,
   // without graphics exports only the pack of the group
   result = plan.withGraphics ? functions.exportWithGraphics(table, plan.groupName, plan.folder, bakeOptions)
                              : functions.exportGroup(table, plan.groupName, plan.folder, false);
   if (result.folder.empty())
      result.folder = plan.folder;
   return result;
}

} // namespace Export2DGroups
