/**
 * @file src/library_sync.cpp
 * @brief Keeping the app list in step with the games on this PC.
 *
 * When turned on (Apps > Keep my games in sync), TunaStream adds:
 *  - Steam games played in the last N days (Steam's own LastPlayed record), and
 *  - games newly installed through the other launchers in the last N days (Epic, GOG, EA,
 *    Ubisoft, Amazon and Microsoft Store record no play times, so a new install is the signal).
 * Synced apps are marked "tuna-sync" in apps.json, and removed again when the game is uninstalled
 * or, for Steam, not played for N days. Apps added by hand are never touched, and a synced app the
 * user deletes stays deleted. Covers come the usual way (box_art): from Steam, by id or by name.
 * Nothing changes while someone is streaming.
 *
 * TunaPlay, the game library in this family, is different: it gets a tile of its own as soon as
 * it is on this PC, whether or not game syncing is turned on, and so do the games marked as
 * favourites in TunaPlay, started through it, and a "Continue: <game>" tile for the game played last
 * in TunaPlay (see sync_tunaplay()).
 */
// standard includes
#include <optional>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

// local includes
#include "config.h"
#include "file_handler.h"
#include "game_library.h"
#include "library_sync.h"
#include "logging.h"
#include "pairing_backup.h"
#include "platform/common.h"
#include "process.h"
#include "rtsp.h"

using namespace std::literals;
namespace fs = std::filesystem;

namespace library_sync {
  namespace {
    constexpr std::size_t MAX_SYNCED = 40;
    /// The "tuna-sync" mark of TunaPlay's own tile.
    const std::string TUNAPLAY_KEY = "tunaplay:tunaplay";
    /// The "Continue: <game>" tile, for the game played last in TunaPlay
    const std::string CONTINUE_KEY = "tunaplay:continue";

    /// TunaPlay's own tiles, which have their own rules (sync_tunaplay)
    bool is_tunaplay_key(const std::string &key) {
      return key == TUNAPLAY_KEY || key == CONTINUE_KEY || key.starts_with("tunaplay-game:");
    }

    std::mutex lock;
    std::condition_variable wake;
    bool wake_requested = false;
    std::atomic_bool started {false};

    std::int64_t now_s() {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    fs::path state_file() {
      return platf::appdata() / "library_sync.json";
    }

    // Settings and memory: what was seen when, what was synced, what the user removed
    nlohmann::json load_state() {
      std::ifstream in {state_file()};
      nlohmann::json j = nlohmann::json::object();
      if (in) {
        try {
          j = nlohmann::json::parse(in);
        } catch (const std::exception &) {
          j = nlohmann::json::object();
        }
      }
      if (!j.is_object()) {
        j = nlohmann::json::object();
      }
      if (!j.contains("enabled")) {
        j["enabled"] = false;
      }
      if (!j.contains("days")) {
        j["days"] = 30;
      }
      for (auto key : {"seen", "synced", "excluded"}) {
        if (!j.contains(key) || !j[key].is_object()) {
          j[key] = nlohmann::json::object();
        }
      }
      return j;
    }

    void save_state(const nlohmann::json &j) {
      std::error_code ec;
      auto path = state_file();
      auto partial = path;
      partial += ".part";
      {
        std::ofstream out {partial, std::ios::trunc};
        out << j.dump(2);
        if (!out) {
          return;
        }
      }
      fs::rename(partial, path, ec);
    }

    std::string lower(std::string s) {
      std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return (char) std::tolower(c);
      });
      return s;
    }

    /**
     * Steam's last-played times, from each account's localconfig.vdf
     * (UserLocalConfigStore > Software > Valve > Steam > apps > <appid> > LastPlayed).
     */
    std::map<std::string, std::int64_t> steam_last_played() {
      std::map<std::string, std::int64_t> out;
      auto root = game_library::steam_dir();
      if (root.empty()) {
        return out;
      }
      std::error_code ec;
      for (const auto &user : fs::directory_iterator {root / "userdata", ec}) {
        std::ifstream in(user.path() / "config" / "localconfig.vdf", std::ios::binary);
        if (!in) {
          continue;
        }
        std::stringstream ss;
        ss << in.rdbuf();
        const std::string text = ss.str();

        // A small KeyValues reader that keeps track of where it is
        std::vector<std::string> path;
        std::string pending;  // a key waiting for its value or block
        bool have_pending = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
          const char c = text[i];
          if (c == '"') {
            std::string token;
            for (++i; i < text.size() && text[i] != '"'; ++i) {
              if (text[i] == '\\' && i + 1 < text.size()) {
                ++i;
              }
              token.push_back(text[i]);
            }
            if (!have_pending) {
              pending = std::move(token);
              have_pending = true;
            } else {
              // key = value
              if (lower(pending) == "lastplayed" && path.size() >= 2 && lower(path[path.size() - 2]) == "apps") {
                try {
                  auto t = (std::int64_t) std::stoll(token);
                  auto &best = out[path.back()];
                  best = std::max(best, t);
                } catch (const std::exception &) {
                }
              }
              have_pending = false;
            }
          } else if (c == '{') {
            path.push_back(have_pending ? pending : std::string {});
            have_pending = false;
          } else if (c == '}') {
            if (!path.empty()) {
              path.pop_back();
            }
            have_pending = false;
          }
        }
      }
      return out;
    }

    /**
     * When each program last ran, by name, from Windows' Prefetch folder: Windows keeps a small
     * file per program there (NAME.EXE-1A2B3C4D.pf) and rewrites it each time the program
     * starts. Other launchers (Epic, GOG, EA, Ubisoft, Amazon, Xbox) keep no play times we can
     * read, so this is how their games' last play is known. Empty where Prefetch is off.
     */
    std::map<std::string, std::int64_t> prefetch_last_run() {
      std::map<std::string, std::int64_t> out;
      std::error_code ec;
#ifdef _WIN32
      const char *windir = std::getenv("SystemRoot");
      const fs::path folder = fs::path {windir ? windir : "C:\\Windows"} / "Prefetch";
      for (const auto &entry : fs::directory_iterator {folder, ec}) {
        const auto name = entry.path().filename().string();
        const auto dash = name.rfind('-');
        if (dash == std::string::npos || lower(entry.path().extension().string()) != ".pf") {
          continue;
        }
        const auto when = fs::last_write_time(entry.path(), ec);
        if (ec) {
          continue;
        }
        // The file's time, as the system clock tells it
        const auto as_system = std::chrono::system_clock::now() +
                               std::chrono::duration_cast<std::chrono::system_clock::duration>(when - fs::file_time_type::clock::now());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(as_system.time_since_epoch()).count();
        auto &best = out[lower(name.substr(0, dash))];
        best = std::max(best, (std::int64_t) seconds);
      }
#endif
      return out;
    }

    /// Programs in a game's folder that aren't the game: setups, crash reporters, redistributables
    bool not_the_game(const std::string &exe) {
      for (const auto *word : {"unins", "setup", "crash", "redist", "vcredist", "dxsetup", "directx", "dotnet", "report", "helper", "updater", "launcherpatcher", "easyanticheat", "eac", "battleye", "ue4prereq", "prereq", "install"}) {
        if (exe.find(word) != std::string::npos) {
          return true;
        }
      }
      return false;
    }

    /// When [g] was last played as far as Windows knows: the newest run of any program in its folder
    std::int64_t game_last_run(const game_library::game_t &g, const std::map<std::string, std::int64_t> &runs) {
      if (runs.empty()) {
        return 0;
      }
      std::set<std::string> exes;
      auto add = [&](const fs::path &p) {
        auto name = lower(p.filename().string());
        if (name.size() > 4 && name.ends_with(".exe") && !not_the_game(name)) {
          exes.insert(name);
        }
      };
      if (!g.cmd.empty()) {
        std::string cmd = g.cmd;
        std::erase(cmd, '"');
        if (const auto end = lower(cmd).find(".exe"); end != std::string::npos) {
          add(fs::path {cmd.substr(0, end + 4)});
        }
      }
      std::error_code ec;
      if (!g.working_dir.empty() && fs::is_directory(g.working_dir, ec)) {
        // The game's folder and one level down (Binaries\Win64 and the like), within reason
        int looked = 0;
        for (auto it = fs::recursive_directory_iterator {g.working_dir, fs::directory_options::skip_permission_denied, ec};
             it != fs::recursive_directory_iterator {} && looked < 4000; it.increment(ec), ++looked) {
          if (ec) {
            break;
          }
          if (it.depth() > 3) {
            it.disable_recursion_pending();
            continue;
          }
          if (it->is_regular_file(ec)) {
            add(it->path());
          }
        }
      }
      std::int64_t best = 0;
      for (const auto &exe : exes) {
        if (auto r = runs.find(exe); r != runs.end()) {
          best = std::max(best, r->second);
        }
      }
      return best;
    }

    nlohmann::json last_result = nlohmann::json::object();

    void sync_once(bool forced) {
      auto state = load_state();
      if (!state.value("enabled", false)) {
        return;
      }
      if (proc::proc.running() || rtsp_stream::session_count() > 0) {
        // Reloading the app list would end a game: next time
        return;
      }

      const auto now = now_s();
      const std::int64_t window = std::clamp(state.value("days", 30), 1, 365) * 86400LL;
      const bool first_run = state["seen"].empty();

      std::map<std::string, game_library::game_t> installed;
      for (auto &g : game_library::find_installed_games()) {
        if (g.source == "program") {
          continue;  // Start menu programs are added by hand only
        }
        installed.emplace(g.source + ":" + g.id, g);
      }
      if (installed.empty()) {
        return;
      }
      const auto played = steam_last_played();
      const auto runs = prefetch_last_run();
      std::map<std::string, std::int64_t> other_played;
      for (const auto &[key, g] : installed) {
        if (g.source != "steam") {
          other_played[key] = game_last_run(g, runs);
        }
      }

      // New installs are noticed from the second sync on: what's here on the first is old
      for (auto &[key, g] : installed) {
        if (!state["seen"].contains(key)) {
          state["seen"][key] = first_run ? 0 : now;
        }
      }

      auto apps_tree = nlohmann::json::parse(file_handler::read_file(config::stream.file_apps.c_str()));
      auto &apps = apps_tree["apps"];
      std::set<std::string> synced_present;
      std::set<std::string> names;
      for (auto &app : apps) {
        names.insert(lower(app.value("name", "")));
        if (app.contains("tuna-sync")) {
          synced_present.insert(app.value("tuna-sync", ""));
        }
      }

      // A synced app that's gone from the list was removed by the user: it stays removed
      for (auto it = state["synced"].begin(); it != state["synced"].end();) {
        if (is_tunaplay_key(it.key())) {
          ++it;
          continue;
        }
        if (!synced_present.count(it.key())) {
          state["excluded"][it.key()] = now;
          it = state["synced"].erase(it);
        } else {
          ++it;
        }
      }

      auto recent = [&](const std::string &key, const game_library::game_t &g) -> std::int64_t {
        if (g.source == "steam") {
          auto p = played.find(g.id);
          return p != played.end() ? p->second : 0;
        }
        // Other launchers: when Windows last ran the game, or when it was newly installed
        auto p = other_played.find(key);
        return std::max(p != other_played.end() ? p->second : 0, state["seen"].value(key, (std::int64_t) 0));
      };
      // Whether we know when this game was last played (Steam always; others when Windows ran it)
      auto known = [&](const std::string &key, const game_library::game_t &g) {
        if (g.source == "steam") {
          return true;
        }
        auto p = other_played.find(key);
        return p != other_played.end() && p->second > 0;
      };

      // Remove: uninstalled, or (Steam) not played for the whole window
      std::vector<std::string> removed;
      for (auto it = apps.begin(); it != apps.end();) {
        if (!it->contains("tuna-sync")) {
          ++it;
          continue;
        }
        const auto key = it->value("tuna-sync", "");
        if (is_tunaplay_key(key)) {
          ++it;  // TunaPlay's tiles have their own rules (sync_tunaplay)
          continue;
        }
        auto g = installed.find(key);
        const bool gone = g == installed.end();
        const bool stale = !gone && known(key, g->second) && recent(key, g->second) < now - window;
        if (gone || stale) {
          removed.push_back(it->value("name", ""));
          names.erase(lower(it->value("name", "")));
          state["synced"].erase(key);
          it = apps.erase(it);
        } else {
          ++it;
        }
      }

      // Add: the most recent first, up to the limit
      std::vector<std::pair<std::int64_t, std::string>> candidates;
      for (auto &[key, g] : installed) {
        if (key == TUNAPLAY_KEY) {
          continue;
        }
        const auto when = recent(key, g);
        if (when < now - window || when == 0 || state["excluded"].contains(key) || synced_present.count(key) || names.count(lower(g.name))) {
          continue;
        }
        candidates.emplace_back(when, key);
      }
      std::sort(candidates.rbegin(), candidates.rend());
      std::vector<std::string> added;
      for (auto &[when, key] : candidates) {
        if (state["synced"].size() >= MAX_SYNCED) {
          break;
        }
        const auto &g = installed.at(key);
        nlohmann::json app {
          {"name", g.name},
          {"cmd", g.cmd},
          {"working-dir", g.working_dir},
          {"detached", g.detached.empty() ? nlohmann::json::array() : nlohmann::json::array({g.detached})},
          {"image-path", ""},
          {"auto-detach", true},
          {"wait-all", true},
          {"exit-timeout", 5},
          {"elevated", false},
          {"exclude-global-prep-cmd", false},
          {"exclude-global-state-cmd", false},
          {"prep-cmd", nlohmann::json::array()},
          {"state-cmd", nlohmann::json::array()},
          {"scale-factor", 100},
          {"allow-client-commands", true},
          {"virtual-display", false},
          {"terminate-on-pause", false},
          {"tuna-sync", key},
        };
        proc::migrate_apps(&apps_tree, &app);
        state["synced"][key] = now;
        names.insert(lower(g.name));
        added.push_back(g.name);
      }

      if (!added.empty() || !removed.empty()) {
        file_handler::write_file(config::stream.file_apps.c_str(), apps_tree.dump(4));
        pairing_backup::save();
        proc::refresh(config::stream.file_apps, false);
        BOOST_LOG(info) << "Game library sync: added "sv << added.size() << ", removed "sv << removed.size();
      }
      save_state(state);

      std::lock_guard lg {lock};
      last_result = {{"at", now}, {"added", added}, {"removed", removed}, {"forced", forced}};
    }

    /**
     * TunaPlay can ask for its tiles back after they were deleted (Settings > On the TV, in
     * TunaPlay): it leaves tunastream-asks.json in its folder, {"bring_back": [keys]}, with keys of
     * TunaPlay's own tiles only ("tunaplay-game:*" for all its favourites). Read once, then removed.
     */
    bool bring_back_asked(const fs::path &dir, nlohmann::json &state) {
      if (dir.empty()) {
        return false;
      }
      std::error_code ec;
      const auto file = dir / "tunastream-asks.json";
      if (!fs::exists(file, ec)) {
        return false;
      }
      bool changed = false;
      try {
        std::ifstream in {file};
        auto asks = nlohmann::json::parse(in);
        for (const auto &key : asks.value("bring_back", nlohmann::json::array())) {
          if (!key.is_string()) {
            continue;
          }
          const auto wanted = key.get<std::string>();
          for (auto it = state["excluded"].begin(); it != state["excluded"].end();) {
            const bool match = wanted == "tunaplay-game:*" ? it.key().starts_with("tunaplay-game:") : it.key() == wanted;
            if (match && is_tunaplay_key(it.key())) {
              BOOST_LOG(info) << "TunaPlay asked for its tile back: "sv << it.key();
              it = state["excluded"].erase(it);
              changed = true;
            } else {
              ++it;
            }
          }
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Reading TunaPlay's request failed: "sv << e.what();
      }
      fs::remove(file, ec);
      return changed;
    }

    /**
     * What TunaStream did with TunaPlay's tiles, for TunaPlay to show (Settings > On the TV):
     * from-tunastream.json in TunaPlay's folder.
     */
    /// What became of TunaPlay's tiles: for TunaPlay (Settings > On the TV) and the Apps page
    nlohmann::json tunaplay_summary(const nlohmann::json &apps, const nlohmann::json &state, bool found) {
      bool tile = false;
      bool hand_added = false;
      std::string carry_on;
      int favourites = 0;
      for (const auto &app : apps) {
        const auto key = app.value("tuna-sync", "");
        if (key == TUNAPLAY_KEY) {
          tile = true;
        } else if (key == CONTINUE_KEY) {
          carry_on = app.value("name", "");
        } else if (key.starts_with("tunaplay-game:")) {
          ++favourites;
        } else if (key.empty() && lower(app.value("name", "")) == "tunaplay") {
          hand_added = true;
        }
      }
      nlohmann::json removed = nlohmann::json::array();
      const auto excluded = state.value("excluded", nlohmann::json::object());
      for (auto it = excluded.begin(); it != excluded.end(); ++it) {
        if (is_tunaplay_key(it.key())) {
          removed.push_back(it.key());
        }
      }
      return {
        {"version", PROJECT_VERSION},
        {"at", now_s()},
        {"found", found},
        {"tile", tile},
        {"hand_added", hand_added},
        {"continue", carry_on},
        {"favourites", favourites},
        {"removed", removed},
      };
    }

    void tell_tunaplay(const fs::path &dir, const nlohmann::json &apps, const nlohmann::json &state, bool found) {
      if (dir.empty()) {
        return;
      }
      const auto out = tunaplay_summary(apps, state, found);
      std::error_code ec;
      auto partial = dir / "from-tunastream.json.part";
      {
        std::ofstream file {partial, std::ios::trunc};
        file << out.dump(2);
        if (!file) {
          return;
        }
      }
      fs::rename(partial, dir / "from-tunastream.json", ec);
    }

    /**
     * TunaPlay's tile: added when TunaPlay appears on this PC, kept pointing at wherever
     * TunaPlay is, and removed when TunaPlay is. This does not depend on game syncing being
     * turned on. If the user deletes the tile it stays deleted, like any synced app.
     */
    void sync_tunaplay() {
      if (proc::proc.running() || rtsp_stream::session_count() > 0) {
        // Reloading the app list would end a game: next time
        return;
      }
      const auto found = game_library::find_tunaplay();
      auto state = load_state();
      auto apps_tree = nlohmann::json::parse(file_handler::read_file(config::stream.file_apps.c_str()));
      auto &apps = apps_tree["apps"];
      if (!apps.is_array()) {
        return;
      }
      // TunaPlay's folder, where it leaves its file for TunaStream and TunaStream answers
      const auto shared_file = game_library::tunaplay_shared_file();
      const auto tunaplay_dir = shared_file.empty() ? fs::path {} : shared_file.parent_path();
      // Files in the user's own folder are read and written as that user, never as SYSTEM
      bool asked_state_change = false;
      platf::run_as_signed_in_user([&]() {
        asked_state_change = bring_back_asked(tunaplay_dir, state);
      });

      auto tile = apps.end();
      bool same_name = false;
      bool hand_tile_fixed = false;
      for (auto it = apps.begin(); it != apps.end(); ++it) {
        if (it->value("tuna-sync", "") == TUNAPLAY_KEY) {
          tile = it;
        } else if (lower(it->value("name", "")) == "tunaplay") {
          // Added by hand: that one is the user's and stands in for TunaStream's own tile. Only
          // this is put right: one that runs TunaPlay.exe with nothing after it (as one picked
          // from the Start menu does) gets --tv, so it opens in its layout for the TV, like
          // TunaStream's own tile. Anything else about it stays as the user set it.
          same_name = true;
          const auto cmd = it->value("cmd", "");
          const auto lcmd = lower(cmd);
          const auto at = lcmd.rfind("tunaplay.exe");
          if (at != std::string::npos) {
            auto rest = cmd.substr(at + std::string("tunaplay.exe").size());
            if (!rest.empty() && rest.front() == '"') {
              rest.erase(0, 1);
            }
            if (rest.find_first_not_of(" \t") == std::string::npos) {
              (*it)["cmd"] = cmd.substr(0, cmd.find_last_not_of(" \t") + 1) + " --tv";
              hand_tile_fixed = true;
            }
          }
        }
      }

      bool changed = hand_tile_fixed;
      bool state_changed = false;
      const char *what = hand_tile_fixed ? "the TunaPlay tile added by hand now opens TunaPlay for the TV (--tv)" : "";
      if (tile != apps.end()) {
        if (!found) {
          apps.erase(tile);
          state["synced"].erase(TUNAPLAY_KEY);
          changed = state_changed = true;
          what = "removed (TunaPlay is no longer on this PC)";
        } else if (tile->value("cmd", "") != found->cmd) {
          (*tile)["cmd"] = found->cmd;
          (*tile)["working-dir"] = found->working_dir;
          changed = true;
          what = "now points at where TunaPlay is";
        }
      } else if (state["synced"].contains(TUNAPLAY_KEY)) {
        // It was added and is gone from the list: the user removed it
        state["excluded"][TUNAPLAY_KEY] = now_s();
        state["synced"].erase(TUNAPLAY_KEY);
        state_changed = true;
      } else if (found && !same_name && !state["excluded"].contains(TUNAPLAY_KEY)) {
        nlohmann::json app {
          {"name", found->name},
          {"cmd", found->cmd},
          {"working-dir", found->working_dir},
          {"detached", nlohmann::json::array()},
          {"image-path", "tunaplay.png"},
          // TunaPlay stays for the whole session and starts the games itself
          {"auto-detach", true},
          {"wait-all", true},
          {"exit-timeout", 5},
          {"elevated", false},
          {"exclude-global-prep-cmd", false},
          {"exclude-global-state-cmd", false},
          {"prep-cmd", nlohmann::json::array()},
          {"state-cmd", nlohmann::json::array()},
          {"scale-factor", 100},
          {"allow-client-commands", true},
          {"virtual-display", false},
          {"terminate-on-pause", false},
          {"tuna-sync", TUNAPLAY_KEY},
        };
        proc::migrate_apps(&apps_tree, &app);
        state["synced"][TUNAPLAY_KEY] = now_s();
        changed = state_changed = true;
        what = "added";
      }

      // TunaPlay's favourites, each a tile of its own
      const auto favourites = found ? game_library::tunaplay_favourites() : std::vector<game_library::game_t> {};
      std::set<std::string> wanted;
      for (const auto &g : favourites) {
        wanted.insert("tunaplay-game:" + g.id);
      }
      int added = 0;
      int removed = 0;
      std::set<std::string> present;
      std::set<std::string> names;
      for (auto it = apps.begin(); it != apps.end();) {
        const auto key = it->value("tuna-sync", "");
        if (key.starts_with("tunaplay-game:") && !wanted.count(key)) {
          state["synced"].erase(key);
          it = apps.erase(it);
          ++removed;
          continue;
        }
        if (!key.empty()) {
          present.insert(key);
        }
        names.insert(lower(it->value("name", "")));
        ++it;
      }
      for (auto it = state["synced"].begin(); it != state["synced"].end();) {
        // Added before and gone from the list: the user removed it
        if (it.key().starts_with("tunaplay-game:") && !present.count(it.key()) && wanted.count(it.key())) {
          state["excluded"][it.key()] = now_s();
          it = state["synced"].erase(it);
          state_changed = true;
        } else {
          ++it;
        }
      }
      for (const auto &g : favourites) {
        const auto key = "tunaplay-game:" + g.id;
        if (present.count(key) || state["excluded"].contains(key) || names.count(lower(g.name))) {
          continue;
        }
        nlohmann::json app {
          {"name", g.name},
          {"cmd", g.cmd},
          {"working-dir", g.working_dir},
          {"detached", nlohmann::json::array()},
          {"image-path", ""},
          {"auto-detach", true},
          {"wait-all", true},
          {"exit-timeout", 5},
          {"elevated", false},
          {"exclude-global-prep-cmd", false},
          {"exclude-global-state-cmd", false},
          {"prep-cmd", nlohmann::json::array()},
          {"state-cmd", nlohmann::json::array()},
          {"scale-factor", 100},
          {"allow-client-commands", true},
          {"virtual-display", false},
          {"terminate-on-pause", false},
          {"tuna-sync", key},
        };
        proc::migrate_apps(&apps_tree, &app);
        state["synced"][key] = now_s();
        names.insert(lower(g.name));
        ++added;
      }
      if (added || removed) {
        changed = state_changed = true;
        BOOST_LOG(info) << "TunaPlay favourites: added "sv << added << ", removed "sv << removed;
      }

      // "Continue: <game>": the game played last in TunaPlay, one tile kept up to date
      const auto last = found ? game_library::tunaplay_last_played() : std::nullopt;
      auto carry_on = std::find_if(apps.begin(), apps.end(), [](const nlohmann::json &app) {
        return app.value("tuna-sync", "") == CONTINUE_KEY;
      });
      if (carry_on != apps.end()) {
        if (!last) {
          apps.erase(carry_on);
          state["synced"].erase(CONTINUE_KEY);
          changed = state_changed = true;
        } else if (const auto name = "Continue: "s + last->name; carry_on->value("name", "") != name || carry_on->value("cmd", "") != last->cmd) {
          (*carry_on)["name"] = name;
          (*carry_on)["cmd"] = last->cmd;
          (*carry_on)["working-dir"] = last->working_dir;
          changed = true;
          BOOST_LOG(info) << "TunaPlay's Continue tile: now "sv << last->name;
        }
      } else if (state["synced"].contains(CONTINUE_KEY)) {
        // It was added and is gone from the list: the user removed it
        state["excluded"][CONTINUE_KEY] = now_s();
        state["synced"].erase(CONTINUE_KEY);
        state_changed = true;
      } else if (last && !state["excluded"].contains(CONTINUE_KEY)) {
        nlohmann::json app {
          {"name", "Continue: "s + last->name},
          {"cmd", last->cmd},
          {"working-dir", last->working_dir},
          {"detached", nlohmann::json::array()},
          {"image-path", ""},
          {"auto-detach", true},
          {"wait-all", true},
          {"exit-timeout", 5},
          {"elevated", false},
          {"exclude-global-prep-cmd", false},
          {"exclude-global-state-cmd", false},
          {"prep-cmd", nlohmann::json::array()},
          {"state-cmd", nlohmann::json::array()},
          {"scale-factor", 100},
          {"allow-client-commands", true},
          {"virtual-display", false},
          {"terminate-on-pause", false},
          {"tuna-sync", CONTINUE_KEY},
        };
        proc::migrate_apps(&apps_tree, &app);
        state["synced"][CONTINUE_KEY] = now_s();
        changed = state_changed = true;
        BOOST_LOG(info) << "TunaPlay's Continue tile: added, for "sv << last->name;
      }

      if (changed) {
        file_handler::write_file(config::stream.file_apps.c_str(), apps_tree.dump(4));
        pairing_backup::save();
        proc::refresh(config::stream.file_apps, false);
        if (*what) {
          BOOST_LOG(info) << "TunaPlay's tile: "sv << what;
        }
      }
      if (state_changed || asked_state_change) {
        save_state(state);
      }
      platf::run_as_signed_in_user([&]() {
        tell_tunaplay(tunaplay_dir, apps, state, found.has_value());
      });
    }

    void loop() {
      std::this_thread::sleep_for(20s);
      // TunaPlay's tile is looked after every two minutes, so it turns up soon after TunaPlay
      // is opened or installed; the stores' games every half hour, or when asked
      std::optional<std::chrono::steady_clock::time_point> games_synced;
      bool forced = false;
      while (true) {
        try {
          sync_tunaplay();
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "TunaPlay's tile: "sv << e.what();
        }
        const auto now = std::chrono::steady_clock::now();
        if (forced || !games_synced || now - *games_synced >= 30min) {
          games_synced = now;
          try {
            sync_once(false);
          } catch (const std::exception &e) {
            BOOST_LOG(warning) << "Game library sync: "sv << e.what();
          }
        }
        std::unique_lock lk {lock};
        wake.wait_for(lk, 2min, [] {
          return wake_requested;
        });
        forced = wake_requested;
        wake_requested = false;
      }
    }
  }  // namespace

  void start() {
    if (started.exchange(true)) {
      return;
    }
    std::thread {loop}.detach();
  }

  void tell_tunaplay_stream(bool active, const std::string &app_name, const std::string &app_cmd, bool detached, const std::string &display, int width, int height, const std::string &device) {
    // Only an end for a start TunaPlay was told of
    static std::mutex told_lock;
    static bool told = false;
    std::lock_guard lg {told_lock};
    if (!active && !told) {
      return;
    }
    try {
      const auto shared_file = game_library::tunaplay_shared_file();
      if (shared_file.empty()) {
        return;
      }
      const auto dir = shared_file.parent_path();
      const auto cmd = lower(app_cmd);
      // Desktop has nothing to run; Steam Big Picture and the like only start something
      const std::string kind = cmd.empty() ? (detached ? "other" : "desktop") : cmd.find("tunaplay.exe") == std::string::npos ? "other" : cmd.find("--launch") != std::string::npos ? "tunaplay-game" : "tunaplay";
      nlohmann::json out {
        {"active", active},
        {"at", now_s()},
        {"kind", kind},
        {"app", app_name},
        {"display", display},
        {"width", width},
        {"height", height},
        {"device", device},
      };
      const auto text = out.dump(2);
      platf::run_as_signed_in_user([&]() {
        std::error_code ec;
        const auto partial = dir / "streaming.json.part";
        {
          std::ofstream file {partial, std::ios::trunc};
          file << text;
          if (!file) {
            return;
          }
        }
        fs::rename(partial, dir / "streaming.json", ec);
      });
      told = active;
    } catch (const std::exception &e) {
      BOOST_LOG(debug) << "Telling TunaPlay about the stream failed: "sv << e.what();
    }
  }

  nlohmann::json status() {
    auto state = load_state();
    nlohmann::json out;
    out["enabled"] = state.value("enabled", false);
    out["days"] = state.value("days", 30);
    out["synced"] = state["synced"].size();
    out["excluded"] = state["excluded"].size();
    // TunaPlay's tiles, when TunaPlay is on this PC or has tiles here
    try {
      auto apps_tree = nlohmann::json::parse(file_handler::read_file(config::stream.file_apps.c_str()));
      const auto apps = apps_tree.value("apps", nlohmann::json::array());
      auto summary = tunaplay_summary(apps, state, false);
      const auto program = game_library::find_tunaplay();
      summary["found"] = program.has_value();
      summary["program"] = program ? program->cmd : "";
      out["tunaplay"] = summary;
    } catch (const std::exception &) {
      out["tunaplay"] = nullptr;
    }
    std::lock_guard lg {lock};
    out["last"] = last_result;
    return out;
  }

  void configure(const nlohmann::json &settings) {
    auto state = load_state();
    if (settings.contains("enabled")) {
      state["enabled"] = settings.value("enabled", false);
    }
    if (settings.contains("days")) {
      state["days"] = std::clamp(settings.value("days", 30), 1, 365);
    }
    if (settings.value("forgetRemoved", false)) {
      state["excluded"] = nlohmann::json::object();
    }
    // TunaPlay's deleted tiles only (its own, Continue, favourites)
    if (settings.value("bringBackTunaPlay", false)) {
      for (auto it = state["excluded"].begin(); it != state["excluded"].end();) {
        it = is_tunaplay_key(it.key()) ? state["excluded"].erase(it) : std::next(it);
      }
    }
    save_state(state);
    run_soon();
  }

  void run_soon() {
    std::lock_guard lg {lock};
    wake_requested = true;
    wake.notify_one();
  }
}  // namespace library_sync
