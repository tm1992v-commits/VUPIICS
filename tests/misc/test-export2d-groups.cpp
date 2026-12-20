// license:GPLv3+
// Copyright (C) 2026 TheMelooh. Written for VUPIICS (not upstream Visual Pinball X).

#include "core/stdafx.h"
#include "../vpx-test.h"

#include "doctest.h"

#include "core/AppCommands.h"
#include "core/VPApp.h"
#include "parts/PartGroup.h"
#include "parts/ball.h"
#include "parts/bumper.h"
#include "parts/dispreel.h"
#include "parts/hittarget.h"
#include "parts/lightseq.h"
#include "parts/pintable.h"
#include "parts/spinner.h"
#include "parts/timer.h"
#include "renderer/Export2D.h"
#include "renderer/Export2DGroups.h"
#include "utils/JSONSerializer.h"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

// Export 2D of the preset groups of parts (Export2DGroups.h): the catalog by part type, the pack of a group and the export
// without graphics. All the tests build their table from the bundled blankTable.vpz (no third party table).

namespace
{

// The groups every part type must belong to (the catalog of Export2DGroups.cpp; "forme del tavolo, rampe, molle, parti
// mobili, luci, tutto"). A part group is never chosen by type: it travels as the ancestor of its parts.
const std::map<ItemTypeEnum, std::set<string>> s_expectedGroups = {
   { eItemSurface, { "forma", "tutto" } },
   { eItemRubber, { "forma", "tutto" } },
   { eItemRamp, { "rampe", "tutto" } },
   { eItemPlunger, { "molle", "tutto" } },
   { eItemFlipper, { "mobili", "tutto" } },
   { eItemBumper, { "mobili", "tutto" } },
   { eItemHitTarget, { "mobili", "tutto" } },
   { eItemSpinner, { "mobili", "tutto" } },
   { eItemGate, { "mobili", "tutto" } },
   { eItemKicker, { "mobili", "tutto" } },
   { eItemTrigger, { "mobili", "tutto" } },
   { eItemLight, { "luci", "tutto" } },
   { eItemFlasher, { "luci", "tutto" } },
   { eItemLightSeq, { "luci", "tutto" } },
   { eItemPrimitive, { "tutto" } },
   { eItemDecal, { "tutto" } },
   { eItemTextbox, { "tutto" } },
   { eItemDispReel, { "tutto" } },
   { eItemTimer, {} },
   { eItemBall, {} },
   { eItemPartGroup, {} },
};

bool ExpectedByType(const ItemTypeEnum type, const string& groupName)
{
   const auto it = s_expectedGroups.find(type);
   return it != s_expectedGroups.end() && it->second.contains(groupName);
}

template <class T>
T* AddTestPart(PinTable* const table, const char* const name)
{
   T* const part = T::COMCreate();
   part->Init(300.f, 400.f, false);
   part->SetName(name);
   table->AddPart(part);
   return part; // the caller releases its own reference
}

// The bundled blank table plus one part of every type it has not, and some part groups: T_GroupB holds T_GroupA, which
// holds T_Bumper (a moving part) and T_Timer; T_GroupTimer holds only T_Timer2 (so it is the ancestor of no group part).
CComObject<PinTable>* BuildTestTable()
{
   CComObject<PinTable>* table;
   CComObject<PinTable>::CreateInstance(&table);
   table->AddRef();
   TestFileFeedback feedback;
   const std::filesystem::path blank = g_app->m_fileLocator.GetAppPath(FileLocator::AppSubFolder::Assets, "blankTable.vpz");
   REQUIRE(SUCCEEDED(table->LoadGameFromFilename(blank, feedback)));

   AddTestPart<Bumper>(table, "T_Bumper")->Release();
   AddTestPart<HitTarget>(table, "T_HitTarget")->Release();
   AddTestPart<Spinner>(table, "T_Spinner")->Release();
   AddTestPart<LightSeq>(table, "T_LightSeq")->Release();
   AddTestPart<DispReel>(table, "T_DispReel")->Release();
   AddTestPart<Ball>(table, "T_Ball")->Release();

   PartGroup* const groupA = AddTestPart<PartGroup>(table, "T_GroupA");
   PartGroup* const groupB = AddTestPart<PartGroup>(table, "T_GroupB");
   PartGroup* const groupTimer = AddTestPart<PartGroup>(table, "T_GroupTimer");
   Timer* const timer1 = AddTestPart<Timer>(table, "T_Timer");
   Timer* const timer2 = AddTestPart<Timer>(table, "T_Timer2");
   for (IEditable* const part : table->GetParts())
   {
      if (part->GetName() == "T_Bumper"s)
         part->SetPartGroup(groupA);
      else if (part->GetName() == "T_Timer"s)
         part->SetPartGroup(groupA);
      else if (part->GetName() == "T_Timer2"s)
         part->SetPartGroup(groupTimer);
   }
   groupA->SetPartGroup(groupB);
   groupA->Release();
   groupB->Release();
   groupTimer->Release();
   timer1->Release();
   timer2->Release();
   return table;
}

std::set<IEditable*> ExpectedParts(PinTable* const table, const string& groupName)
{
   std::set<IEditable*> expected;
   for (IEditable* const part : table->GetParts())
      if (ExpectedByType(part->GetItemType(), groupName))
      {
         expected.insert(part);
         for (PartGroup* group = part->GetPartGroup(); group != nullptr; group = group->GetPartGroup())
            expected.insert(group);
      }
   return expected;
}

string ReadText(const std::filesystem::path& file)
{
   std::ifstream in(file, std::ios::binary);
   std::stringstream content;
   content << in.rdbuf();
   return content.str();
}

std::filesystem::path GroupsTmpDir(const char* const name)
{
   const std::filesystem::path dir = GetTestTmpDir() / name;
   std::error_code ec;
   std::filesystem::remove_all(dir, ec);
   std::filesystem::create_directories(dir, ec);
   return dir;
}

} // namespace

TEST_CASE("Export 2D groups: catalog and parts by type")
{
   // The catalog: names for a menu, found whatever the case
   const vector<string> names = Export2DGroups::Names();
   CHECK(names == vector<string> { "forma", "rampe", "molle", "mobili", "luci", "tutto" });
   CHECK(Export2DGroups::Catalog().size() == names.size());
   CHECK(Export2DGroups::Find("rampe") != nullptr);
   CHECK(Export2DGroups::Find("RAMPE") != nullptr);
   CHECK(Export2DGroups::Find("forma")->types == vector<ItemTypeEnum> { eItemSurface, eItemRubber });
   CHECK(Export2DGroups::Find("boh") == nullptr);
   CHECK(Export2DGroups::Find("") == nullptr);

   CComObject<PinTable>* const table = BuildTestTable();
   PinTable* const t = table;

   // Every part of the table falls in the groups of its type, its part group ancestors travel with it, timers and the
   // ball are in no group. The parts keep the order of the table.
   for (const string& groupName : names)
   {
      INFO("group ", groupName);
      const std::set<IEditable*> expected = ExpectedParts(t, groupName);
      const vector<IEditable*> parts = Export2DGroups::Parts(t, groupName);
      std::set<IEditable*> actual(parts.begin(), parts.end());
      CHECK(actual == expected);
      CHECK(actual.size() == parts.size()); // no duplicates
      // table order
      vector<IEditable*> expectedOrder;
      for (IEditable* const part : t->GetParts())
         if (expected.contains(part))
            expectedOrder.push_back(part);
      CHECK(parts == expectedOrder);
   }

   // Spots named explicitly: a moving part in a nested part group brings both groups, the timer of the same group does
   // not travel, the group holding only a timer is not exported
   const vector<IEditable*> mobili = Export2DGroups::Parts(t, "mobili");
   const auto hasPart = [&mobili](const char* const name) { return std::ranges::any_of(mobili, [name](const IEditable* part) { return part->GetName() == name; }); };
   CHECK(hasPart("T_Bumper"));
   CHECK(hasPart("T_GroupA"));
   CHECK(hasPart("T_GroupB"));
   CHECK(!hasPart("T_Timer"));
   CHECK(!hasPart("T_Timer2"));
   CHECK(!hasPart("T_GroupTimer"));
   CHECK(!hasPart("T_Ball"));
   const vector<IEditable*> tutto = Export2DGroups::Parts(t, "tutto");
   const auto hasTutto = [&tutto](const char* const name) { return std::ranges::any_of(tutto, [name](const IEditable* part) { return part->GetName() == name; }); };
   CHECK(!hasTutto("T_Timer"));
   CHECK(!hasTutto("T_Timer2"));
   CHECK(!hasTutto("T_GroupTimer")); // it holds only a timer, so it is the ancestor of no part of the group
   CHECK(!hasTutto("T_Ball"));
   for (IEditable* const part : tutto)
   {
      CHECK(part->GetItemType() != eItemTimer);
      CHECK(part->GetItemType() != eItemBall);
   }

   // Unknown group, no table
   CHECK(Export2DGroups::Parts(t, "boh").empty());
   CHECK(Export2DGroups::Parts(nullptr, "rampe").empty());

   table->Release();
}

TEST_CASE("Export 2D groups: the pack and the manifest of a group")
{
   std::error_code ec;
   CComObject<PinTable>* const table = BuildTestTable();

   // The pack of the whole table, to compare the files of the parts byte by byte
   const std::filesystem::path wholePack = GroupsTmpDir("gruppi-intero");
   {
      TestFileFeedback feedback;
      REQUIRE(SUCCEEDED(table->SaveToJSON(wholePack, feedback)));
   }

   const std::filesystem::path outDir = GroupsTmpDir("gruppi-pack");
   for (const char* const groupName : { "mobili", "luci", "rampe" })
   {
      INFO("group ", groupName);
      const vector<IEditable*> parts = Export2DGroups::Parts(table, groupName);
      REQUIRE(!parts.empty());
      const std::filesystem::path groupFolder = outDir / groupName;
      const Export2DGroups::ExportResult result = Export2DGroups::ExportGroup(table, groupName, groupFolder, false);
      CHECK(result.ok);
      CHECK(result.error.empty());
      CHECK(result.folder == groupFolder);
      CHECK(result.parts.size() == parts.size());

      // The pack of the group: a regular VPZ pack, with its manifest, in tavolo/
      const std::filesystem::path pack = groupFolder / "tavolo";
      CHECK(std::filesystem::exists(pack / "manifest.json"));
      CHECK(std::filesystem::exists(pack / "table.json"));
      CHECK(std::filesystem::exists(pack / "parts"));
      const nlohmann::ordered_json packManifest = nlohmann::ordered_json::parse(std::ifstream(pack / "manifest.json"));
      CHECK(packManifest["$type"].get<string>() == "manifest");
      CHECK(packManifest["file_format"].get<string>() == "vpinball-pack");

      // Exactly the parts of the group, each file as the whole table writes it (same text)
      size_t partFiles = 0;
      for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(pack / "parts"))
         if (entry.path().extension() == ".json")
            partFiles++;
      CHECK(partFiles == parts.size());
      for (IEditable* const part : parts)
      {
         const string file = JSONSerializer::SanitizeFileName(part->GetName()) + ".json";
         CHECK(std::filesystem::exists(pack / "parts" / file));
         const string expectedText = ReadText(wholePack / "parts" / file);
         const string actualText = ReadText(pack / "parts" / file);
         CHECK(!expectedText.empty());
         nlohmann::ordered_json expected = nlohmann::ordered_json::parse(expectedText);
         nlohmann::ordered_json actual = nlohmann::ordered_json::parse(actualText);
         // The part has all the fields the whole table saves. The only field that differs is the legacy layer index
         // ("legacy_layer"), written for older VPX versions as the position of the part's top level layer in the table:
         // the group table has fewer layers, so the index changes. The named layer and part group travel unchanged.
         CHECK(actual.contains("legacy_layer") == expected.contains("legacy_layer"));
         expected.erase("legacy_layer");
         actual.erase("legacy_layer");
         INFO("part ", part->GetName());
         CHECK(actual.dump() == expected.dump());
      }

      // The pack loads back as a table holding only the parts of the group, with the table definition of the table it
      // comes from (its size, not the default 0 x 0 of a partial pack)
      CComObject<PinTable>* reloaded;
      CComObject<PinTable>::CreateInstance(&reloaded);
      reloaded->AddRef();
      TestFileFeedback loadFeedback;
      REQUIRE(SUCCEEDED(reloaded->LoadGameFromFilename(pack, loadFeedback)));
      CHECK(reloaded->GetParts().size() == parts.size());
      std::set<string> expectedNames, loadedNames;
      for (IEditable* const part : parts)
         expectedNames.insert(part->GetName());
      for (IEditable* const part : reloaded->GetParts())
         loadedNames.insert(part->GetName());
      CHECK(loadedNames == expectedNames);
      CHECK(reloaded->m_right == table->m_right);
      CHECK(reloaded->m_bottom == table->m_bottom);
      CHECK(reloaded->m_Gravity == table->m_Gravity);
      CHECK(reloaded->m_tableName == table->m_tableName);
      CHECK(reloaded->m_author == table->m_author);
      // no script travels with a group
      CHECK(reloaded->m_script_text.empty());
      reloaded->Release();

      // The parts keep the order of the table (z-order): the pack lists them in the same relative order, the part
      // groups first as the table writer does
      {
         const nlohmann::ordered_json tableDoc = nlohmann::ordered_json::parse(ReadText(pack / "table.json"));
         vector<string> groupFirst, others;
         for (IEditable* const part : parts)
            (part->GetItemType() == eItemPartGroup ? groupFirst : others).push_back(JSONSerializer::SanitizeFileName(part->GetName()));
         groupFirst.insert(groupFirst.end(), others.begin(), others.end());
         vector<string> packOrder;
         for (const nlohmann::ordered_json& name : tableDoc["parts"])
            packOrder.push_back(name.get<string>());
         CHECK(packOrder == groupFirst);
      }

      // The manifest of the group package: schema 1, the additive "gruppo" field, the SHA-256 of every file
      const nlohmann::json manifest = nlohmann::json::parse(ReadText(groupFolder / "pacchetto.json"));
      CHECK(manifest["schema"].get<string>() == "pinball-editor-2d/bake");
      CHECK(manifest["versione_schema"].get<int>() == 1);
      CHECK(manifest["tavolo"].get<string>() == "tavolo");
      REQUIRE(manifest.contains("gruppo"));
      CHECK(manifest["gruppo"]["nome"].get<string>() == groupName);
      CHECK(manifest["gruppo"]["con_grafica"].get<bool>() == false);
      CHECK(manifest["gruppo"]["tavolo_origine"].get<string>() == "blankTable.vpz");
      std::set<string> manifestParts;
      for (const string& name : manifest["gruppo"]["pezzi"])
         manifestParts.insert(name);
      CHECK(manifestParts == expectedNames);
      // every file of the folder is in the manifest with its size and SHA-256, and nothing else
      std::set<string> listed;
      for (const auto& [key, value] : manifest["file"].items())
      {
         listed.insert(key);
         const std::filesystem::path file = groupFolder / key;
         INFO("file ", key);
         REQUIRE(std::filesystem::exists(file));
         uint64_t size = 0;
         CHECK(value["sha256"].get<string>() == Export2D::Sha256File(file, size));
         CHECK(value["byte"].get<uint64_t>() == size);
      }
      CHECK(!listed.contains("pacchetto.json"));
      CHECK(listed.contains("tavolo/table.json"));
      CHECK(listed.contains("tavolo/manifest.json"));
      size_t filesInFolder = 0;
      for (const auto& entry : std::filesystem::recursive_directory_iterator(groupFolder, ec))
         if (entry.is_regular_file() && entry.path() != groupFolder / "pacchetto.json")
            filesInFolder++;
      CHECK(listed.size() == filesInFolder);
   }
   std::filesystem::remove_all(wholePack, ec);
   std::filesystem::remove_all(outDir, ec);
   table->Release();
}

TEST_CASE("Export 2D groups: without graphics, from the command")
{
   std::error_code ec;
   CComObject<PinTable>* const table = BuildTestTable();

   // The table as a file, as the command line command reads it
   const std::filesystem::path tableDir = GroupsTmpDir("gruppi-comando");
   const std::filesystem::path tableFile = tableDir / "sintetico.vpz";
   {
      TestFileFeedback feedback;
      REQUIRE(SUCCEEDED(table->SaveToJSON(tableFile, feedback)));
   }

   // VPX_EXPORT2D_GRAFICA=0: the parts of the group only, with no bake
#ifdef _WIN32
   _putenv_s("VPX_EXPORT2D_GRAFICA", "0");
#else
   setenv("VPX_EXPORT2D_GRAFICA", "0", 1);
#endif
   CHECK(!Export2D::GroupWithGraphics());

   Export2DGroupCommand command(tableFile, "molle");
   command.Execute();
   REQUIRE(command.GetExitCode() == 0);

   // The group folder is next to the table
   const std::filesystem::path groupFolder = tableDir / "sintetico_2d" / "gruppi" / "molle";
   CHECK(command.GetGroupFolder() == groupFolder);
   REQUIRE(std::filesystem::exists(groupFolder));
   const std::filesystem::path pack = groupFolder / "tavolo";
   CHECK(std::filesystem::exists(pack / "table.json"));
   CHECK(std::filesystem::exists(pack / "manifest.json"));
   CHECK(std::filesystem::exists(groupFolder / "pacchetto.json"));
   // without graphics: nothing of a bake is there
   CHECK(!std::filesystem::exists(groupFolder / "fondo.png"));
   CHECK(!std::filesystem::exists(groupFolder / "play2d.json"));
   CHECK(!std::filesystem::exists(groupFolder / "sopra.png"));
   CHECK(!std::filesystem::exists(groupFolder / "editor2d.json"));
   CHECK(!std::filesystem::exists(groupFolder / "fondo.json"));

   // table.json lists only the parts of the group, in the order of the table, and has the table definition of the table
   const nlohmann::ordered_json tableDoc = nlohmann::ordered_json::parse(ReadText(pack / "table.json"));
   vector<IEditable*> const parts = Export2DGroups::Parts(table, "molle");
   REQUIRE(!parts.empty());
   REQUIRE(tableDoc["parts"].is_array());
   CHECK(tableDoc["parts"].size() == parts.size());
   for (size_t i = 0; i < parts.size() && i < tableDoc["parts"].size(); i++)
      CHECK(tableDoc["parts"][i].get<string>() == JSONSerializer::SanitizeFileName(parts[i]->GetName()));
   CHECK(tableDoc.contains("left"));
   CHECK(tableDoc["right"].get<float>() == table->m_right);
   // no script in the group pack (the file, when written, is empty)
   if (std::filesystem::exists(pack / "script.vbs"))
      CHECK(ReadText(pack / "script.vbs").empty());

   // The manifest: the group without graphics and the SHA-256 of every file
   const nlohmann::json manifest = nlohmann::json::parse(ReadText(groupFolder / "pacchetto.json"));
   REQUIRE(manifest.contains("gruppo"));
   CHECK(manifest["gruppo"]["nome"].get<string>() == "molle");
   CHECK(manifest["gruppo"]["con_grafica"].get<bool>() == false);
   CHECK(manifest["gruppo"]["tavolo_origine"].get<string>() == "sintetico.vpz");
   CHECK(manifest["gruppo"]["pezzi"].size() == parts.size());
   size_t checked = 0;
   for (const auto& [key, value] : manifest["file"].items())
   {
      const std::filesystem::path file = groupFolder / key;
      INFO("file ", key);
      REQUIRE(std::filesystem::exists(file));
      uint64_t size = 0;
      CHECK(value["sha256"].get<string>() == Export2D::Sha256File(file, size));
      CHECK(value["byte"].get<uint64_t>() == size);
      checked++;
   }
   CHECK(checked > 0);
   CHECK(manifest["file"].contains("tavolo/table.json"));

   // The pack reads back as a table with the parts of the group and the size of the original table
   CComObject<PinTable>* reloaded;
   CComObject<PinTable>::CreateInstance(&reloaded);
   reloaded->AddRef();
   TestFileFeedback loadFeedback;
   REQUIRE(SUCCEEDED(reloaded->LoadGameFromFilename(pack, loadFeedback)));
   CHECK(reloaded->GetParts().size() == parts.size());
   CHECK(reloaded->m_right == table->m_right);
   CHECK(reloaded->m_bottom == table->m_bottom);
   reloaded->Release();

   // A wrong group name is refused: nothing is written, the command fails
   Export2DGroupCommand bad(tableFile, "boh");
   bad.Execute();
   CHECK(bad.GetExitCode() != 0);
   CHECK(bad.GetGroupFolder().empty());

   std::filesystem::remove_all(tableDir, ec);
   table->Release();
}

TEST_CASE("Export 2D groups: with graphics, the manifest the bake keeps and the work folder")
{
   std::error_code ec;
   CComObject<PinTable>* const table = BuildTestTable();
   const std::filesystem::path dir = GroupsTmpDir("gruppi-con-grafica");
   const std::filesystem::path tableFile = dir / "sintetico.vpz";
   {
      TestFileFeedback feedback;
      REQUIRE(SUCCEEDED(table->SaveToJSON(tableFile, feedback)));
   }

   // The pack and the manifest of a group with graphics: "con_grafica" true, and the pack is where the bake expects it
   // (<final folder>/gruppi/<group>/tavolo), so the 2D export of that pack is the bake of the group
   const std::filesystem::path groupFolder = dir / "sintetico_2d" / "gruppi" / "luci";
   const Export2DGroups::ExportResult result = Export2DGroups::ExportGroup(table, "luci", groupFolder, true);
   REQUIRE(result.ok);
   CHECK(Export2DGroups::IsGroupPackFolder(groupFolder / "tavolo", "luci"));
   CHECK(!Export2DGroups::IsGroupPackFolder(tableFile, "luci"));
   CHECK(!Export2DGroups::IsGroupPackFolder(groupFolder / "tavolo", "molle"));
   CHECK(!Export2DGroups::IsGroupPackFolder(groupFolder, "luci"));

   // The "gruppo" field of the manifest read back (the bake of the group keeps it in the final manifest). The table
   // was loaded from blankTable.vpz and saved to sintetico.vpz: the origin is the file the table was loaded from
   Export2DGroups::GroupInfo info;
   REQUIRE(Export2DGroups::ReadGroupInfo(groupFolder, info));
   CHECK(info.name == "luci");
   CHECK(info.withGraphics);
   CHECK(info.originTable == "blankTable.vpz");
   CHECK(info.parts == result.parts);
   Export2DGroups::GroupInfo none;
   CHECK(!Export2DGroups::ReadGroupInfo(dir, none));                     // no manifest in this folder
   CHECK(!Export2DGroups::ReadGroupInfo(groupFolder / "tavolo", none)); // the VPX pack manifest has no "gruppo" field

   // The manifest written again at the end of the bake (as the final step of the Export 2D does): the files of the bake
   // are listed with their SHA-256 and the "gruppo" field stays, with graphics true
   {
      std::ofstream f(groupFolder / "play2d.json", std::ios::trunc);
      f << "{}\n";
   }
   std::filesystem::create_directories(groupFolder / "velati", ec);
   {
      std::ofstream f(groupFolder / "velati" / "insert.png", std::ios::binary | std::ios::trunc);
      f << "not really a png";
   }
   REQUIRE(Export2DGroups::WritePackageManifest(groupFolder, info.originTable, &info));
   Export2DGroups::GroupInfo after;
   REQUIRE(Export2DGroups::ReadGroupInfo(groupFolder, after));
   CHECK(after.name == "luci");
   CHECK(after.withGraphics);
   CHECK(after.originTable == "blankTable.vpz");
   CHECK(after.parts == result.parts);
   const nlohmann::json manifest = nlohmann::json::parse(ReadText(groupFolder / "pacchetto.json"));
   CHECK(manifest["gruppo"]["con_grafica"].get<bool>() == true);
   CHECK(manifest["file"].contains("play2d.json"));
   CHECK(manifest["file"].contains("velati/insert.png"));
   CHECK(manifest["file"].contains("tavolo/table.json"));
   for (const auto& [key, value] : manifest["file"].items())
   {
      const std::filesystem::path file = groupFolder / key;
      INFO("file ", key);
      REQUIRE(std::filesystem::exists(file));
      uint64_t size = 0;
      CHECK(value["sha256"].get<string>() == Export2D::Sha256File(file, size));
      CHECK(value["byte"].get<uint64_t>() == size);
   }

   // The work folder of the bake of a group: in gruppi/<group> under the work folder of the table (VPX_EXPORT2D when
   // set, else <table>_2d_lavoro next to the table), never the folder of the whole table's asset register
   const char* const previous = std::getenv("VPX_EXPORT2D");
   const string previousValue = previous ? previous : "";
#ifdef _WIN32
   _putenv_s("VPX_EXPORT2D", "");
#else
   unsetenv("VPX_EXPORT2D");
#endif
   CHECK(Export2DGroups::GroupWorkFolder(tableFile, "luci") == dir / "sintetico_2d_lavoro" / "gruppi" / "luci");
   const std::filesystem::path work = dir / "lavoro";
#ifdef _WIN32
   _putenv_s("VPX_EXPORT2D", PathToUTF8(work).c_str());
#else
   setenv("VPX_EXPORT2D", PathToUTF8(work).c_str(), 1);
#endif
   CHECK(Export2DGroups::GroupWorkFolder(tableFile, "luci") == work / "gruppi" / "luci");
#ifdef _WIN32
   _putenv_s("VPX_EXPORT2D", previousValue.c_str());
#else
   if (previous)
      setenv("VPX_EXPORT2D", previousValue.c_str(), 1);
   else
      unsetenv("VPX_EXPORT2D");
#endif

   std::filesystem::remove_all(dir, ec);
   table->Release();
}

TEST_CASE("Export 2D groups: the Convert to 2D panel logic")
{
   // The defaults of the Convert to 2D panel: the whole table, with graphics
   Export2DGroups::ConvertChoice defaults;
   CHECK(defaults.groupName == "tutto");
   CHECK(defaults.withGraphics == true);

   // The catalog read by the panel with no table open: every group has a short title and one line of explanation
   const vector<string> names = Export2DGroups::Names();
   REQUIRE(Export2DGroups::Catalog().size() == names.size());
   for (size_t i = 0; i < names.size(); i++)
   {
      const Export2DGroups::Group& group = Export2DGroups::Catalog()[i];
      INFO("group ", group.name);
      CHECK(group.name == names[i]);
      CHECK(!group.title.empty());
      CHECK(group.title.find('\n') == string::npos);
      CHECK(!group.description.empty());
      CHECK(group.description.find('\n') == string::npos);
      CHECK(Export2DGroups::Find(group.name) == &group);
   }

   // What the button plans: the catalog group, the graphics flag and the folder <table>_2d/gruppi/<group>
   const std::filesystem::path tableFile = std::filesystem::path("/tmp/tabelle di prova") / "sintetico.vpz";
   Export2DGroups::ConvertChoice choice { "luci", false };
   Export2DGroups::ConvertPlan plan = Export2DGroups::PlanConvertTo2D(tableFile, choice);
   CHECK(plan.ok);
   CHECK(plan.error.empty());
   CHECK(plan.groupName == "luci");
   CHECK(plan.withGraphics == false);
   CHECK(plan.folder == Export2DGroups::GroupFolder(tableFile, "luci"));
   CHECK(plan.folder == std::filesystem::path("/tmp/tabelle di prova") / "sintetico_2d" / "gruppi" / "luci");
   choice.groupName = "LUCI"; // found whatever the case, the catalog name is used
   plan = Export2DGroups::PlanConvertTo2D(tableFile, choice);
   CHECK(plan.ok);
   CHECK(plan.groupName == "luci");
   plan = Export2DGroups::PlanConvertTo2D(tableFile, { "boh", true });
   CHECK(!plan.ok);
   CHECK(plan.error.find("unknown group") != string::npos);
   plan = Export2DGroups::PlanConvertTo2D(std::filesystem::path(), { "tutto", true });
   CHECK(!plan.ok);
   CHECK(plan.error.find("save it first") != string::npos);

   // Which function the button calls and with which values: the two functions are stand-ins here, so no bake runs
   CComObject<PinTable>* const table = BuildTestTable();
   struct Call
   {
      bool called = false;
      PinTable* table = nullptr;
      string group;
      std::filesystem::path folder;
      bool withGraphics = false;
      vector<string> bakeOptions;
   };
   Call plain, baked;
   Export2DGroups::ConvertTo2DFunctions standIns;
   standIns.exportGroup = [&plain](PinTable* t, const string& group, const std::filesystem::path& folder, const bool withGraphics)
   {
      plain = { true, t, group, folder, withGraphics, {} };
      Export2DGroups::ExportResult result;
      result.ok = true;
      result.folder = folder;
      result.parts = { "P1", "P2" };
      return result;
   };
   standIns.exportWithGraphics = [&baked](PinTable* t, const string& group, const std::filesystem::path& folder, const vector<string>& bakeOptions)
   {
      baked = { true, t, group, folder, true, bakeOptions };
      Export2DGroups::ExportResult result;
      result.ok = true;
      result.folder = folder;
      result.parts = { "L1" };
      return result;
   };

   // Without graphics: ExportGroup(table, group, folder, false)
   plain = Call();
   baked = Call();
   Export2DGroups::ExportResult result = Export2DGroups::RunConvertTo2D(table, { "rampe", false }, {}, standIns);
   CHECK(result.ok);
   CHECK(result.folder == Export2DGroups::GroupFolder(table->m_filename, "rampe"));
   CHECK(result.parts == vector<string> { "P1", "P2" });
   REQUIRE(plain.called);
   CHECK(!baked.called);
   CHECK(plain.table == table);
   CHECK(plain.group == "rampe");
   CHECK(plain.folder == Export2DGroups::GroupFolder(table->m_filename, "rampe"));
   CHECK(plain.withGraphics == false);

   // With graphics (the default choice): ExportGroupWithGraphics(table, group, folder, bakeOptions), same values
   plain = Call();
   baked = Call();
   const vector<string> options = { "-PrefPath"s, "/programma/export2d/"s, "-Ini"s, "/tavolo_2d_lavoro/schermo_2d.ini"s };
   result = Export2DGroups::RunConvertTo2D(table, defaults, options, standIns);
   CHECK(result.ok);
   CHECK(result.folder == Export2DGroups::GroupFolder(table->m_filename, "tutto"));
   REQUIRE(baked.called);
   CHECK(!plain.called);
   CHECK(baked.table == table);
   CHECK(baked.group == "tutto");
   CHECK(baked.folder == Export2DGroups::GroupFolder(table->m_filename, "tutto"));
   CHECK(baked.bakeOptions == options);

   // Unknown group or no table: an error, no function called
   plain = Call();
   baked = Call();
   result = Export2DGroups::RunConvertTo2D(table, { "boh", true }, options, standIns);
   CHECK(!result.ok);
   CHECK(result.error.find("unknown group") != string::npos);
   CHECK(!plain.called);
   CHECK(!baked.called);
   result = Export2DGroups::RunConvertTo2D(nullptr, defaults, options, standIns);
   CHECK(!result.ok);
   CHECK(result.error == "no table");
   CHECK(!plain.called);
   CHECK(!baked.called);
   table->Release();

   // The real functions of the panel: without graphics the group folder is written by ExportGroup (no bake processes)
   std::error_code ec;
   const std::filesystem::path dir = GroupsTmpDir("gruppi-pannello");
   const std::filesystem::path savedTable = dir / "sintetico.vpz";
   {
      CComObject<PinTable>* const source = BuildTestTable();
      TestFileFeedback feedback;
      REQUIRE(SUCCEEDED(source->SaveToJSON(savedTable, feedback)));
      source->Release();
   }
   CComObject<PinTable>* loaded;
   CComObject<PinTable>::CreateInstance(&loaded);
   loaded->AddRef();
   {
      TestFileFeedback feedback;
      REQUIRE(SUCCEEDED(loaded->LoadGameFromFilename(savedTable, feedback)));
   }
   result = Export2DGroups::RunConvertTo2D(loaded, { "molle", false }, {}, Export2DGroups::DefaultConvertTo2DFunctions());
   CHECK(result.ok);
   const std::filesystem::path groupFolder = dir / "sintetico_2d" / "gruppi" / "molle";
   CHECK(result.folder == groupFolder);
   CHECK(!result.parts.empty());
   CHECK(std::filesystem::exists(groupFolder / "tavolo" / "table.json"));
   CHECK(std::filesystem::exists(groupFolder / "pacchetto.json"));
   CHECK(!std::filesystem::exists(groupFolder / "fondo.png"));
   CHECK(!std::filesystem::exists(groupFolder / "play2d.json"));
   const nlohmann::json manifest = nlohmann::json::parse(ReadText(groupFolder / "pacchetto.json"));
   REQUIRE(manifest.contains("gruppo"));
   CHECK(manifest["gruppo"]["nome"].get<string>() == "molle");
   CHECK(manifest["gruppo"]["con_grafica"].get<bool>() == false);
   CHECK(manifest["gruppo"]["tavolo_origine"].get<string>() == "sintetico.vpz");
   loaded->Release();
   std::filesystem::remove_all(dir, ec);
}
