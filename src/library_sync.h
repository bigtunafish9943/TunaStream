/**
 * @file src/library_sync.h
 * @brief Keeping the app list in step with the games on this PC.
 */
#pragma once

// lib includes
#include <string>

#include <nlohmann/json.hpp>

namespace library_sync {
  /// Start syncing in the background: shortly after start, then every 30 minutes.
  void start();

  /// The settings and the last sync, for the Apps page.
  nlohmann::json status();

  /// Change the settings: {"enabled", "days"}. Syncs straight away when turned on.
  void configure(const nlohmann::json &settings);

  /// Sync now (on a background thread). Skipped while someone streams.
  void run_soon();

  /**
   * Tell TunaPlay a stream started or ended (streaming.json in TunaPlay's folder), so a
   * TunaPlay already open on the PC takes its TV layout on the stream's screen when the stream
   * is TunaPlay's or the desktop's, and goes back after. Written as the signed-in user.
   */
  void tell_tunaplay_stream(bool active, const std::string &app_name, const std::string &app_cmd, bool detached, const std::string &display, int width, int height, const std::string &device);
}  // namespace library_sync
