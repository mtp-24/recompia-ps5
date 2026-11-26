// SPDX-License-Identifier: GPL-3.0-or-later
// Game layer: the player's save on the host's disk, for the modules that work on its files while the game is not using them (the
// UUID repair). The save is <save dir>/account/<key>/ ([fs] save_dir; fs.cpp names the folder after the
// profile's user) with <key>.meta next to it.
#pragma once
#include <cstddef>
#include <filesystem>
#include <string>

namespace nxrt::games::pkp::save_files {

// The files and folders beside account/ that the game layer writes for the saved world, named once here. All of them belong to the world
// the account folder holds, so the save archive moves them with it (kWorldFiles, game::Info::save_world_files): the play time is the
// save's own count; the co-op bag records are the group's players' bags in that world; the co-op copy's stamp, the other members' known
// stamps and a received copy on its way in all describe that world's files.
constexpr const char* kPlayTimeFile = "play_time.ini";       // pkp_play_time.cpp (the launcher reads it under this name, play_time.rs)
constexpr const char* kBagsFolder = "bags";                  // pkp_coop_bags.cpp: <member key>.bin
constexpr const char* kCoopStampFile = "stamp.json";         // pkp_coop_saveset.cpp (coop_save.rs STAMP)
constexpr const char* kCoopPeersFile = "peers.json";         // pkp_coop_saveset.cpp (coop_save.rs PEERS)
constexpr const char* kCoopIncomingFolder = "incoming";      // pkp_coop_saveset.cpp: a received copy before it is applied
inline constexpr const char* kWorldFiles[] = {kPlayTimeFile, kBagsFolder, kCoopStampFile, kCoopPeersFile, kCoopIncomingFolder, nullptr};

std::filesystem::path from_u8(const std::string& s);
std::string u8(const std::filesystem::path& p);

// [fs] save_dir.
std::filesystem::path save_dir();
// The account save's folder name: the profile user's Uid, its 16 bytes in memory order, as hex.
std::string account_key();
// <save dir>/account/<key>.
std::filesystem::path account_dir();
// True while the save has a commit the game did not finish (<key>.commit): its files are then not one consistent save.
bool commit_pending();

// Copies the account save (and <key>.meta) to <save dir>/<folder>/<yyyymmdd-hhmmss>/<key>. With keep above 0 only the newest `keep`
// copies of that folder stay. False when there is no save, a commit is pending or the copy failed (*error says which, empty for no save).
bool copy_account(const char* folder, size_t keep, std::filesystem::path* where, std::string* error);

}  // namespace nxrt::games::pkp::save_files
