// ARMOR-NODE-RADAR - what the panel (HTTP) and the Bluetooth channel both do: the status, the settings and the search for Wi-Fi networks.
// Copyright (C) 2026 JuanenRac (Electro Hobby 3D) <electrohobby3d@gmail.com>. GPL-3.0-or-later.
#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "core/node_config.hpp"

namespace armor::api {

std::string version_text();
std::string status_json();          // node, network, broker, light and radars, as the Overview page shows them
std::string radars_json();           // the state of the three radars
std::string config_get_json();      // {"config":{...},"channel_auto":n,"firmware":"x.y.z"}: no password ever leaves the node
// The same document the flash keeps, secrets and all: an admin downloading the node's whole configuration to load onto an identical
// unit (manufacturing a batch of nodes), not something the ordinary panel pages ever call.
std::string config_export_json(bool order_key);
std::string problems_json(const config::Problems& problems);   // [{"path":..,"code":..}]

enum class PutResult { kSaved, kInvalid, kStorage };
// Loads a file made by config_export_json (or a bare settings document) as a whole: every setting is read and checked, against the others as well, before anything is stored. With `dry_run` it only
// checks. See core/config_transfer.hpp.
enum class ImportResult { kApplied, kChecked, kInvalid, kStorage, kWouldLockOut };
// `shuts_out` says whether the settings of the file would shut out the person who is loading it: they are then not stored.
ImportResult import_config(std::string_view document, bool dry_run, config::Problems& problems, bool& restart_required, const std::function<bool(const config::Settings&)>& shuts_out);

// The two members the radar node adds to its health report (see core/radar_report.hpp): `"sensors":[...],"radar":{...}`.
std::string health_members_json();
// Applies a (partial) settings document on top of the stored one: checked in full, and stored only when nothing is wrong.
PutResult put_config(std::string_view document, config::Problems& problems, bool& restart_required);

// The Wi-Fi networks in range: {"networks":[{"ssid","rssi","channel","security"}]}, strongest first. False, with a code, when the radio is busy.
bool wifi_scan_json(std::string& data, std::string& error);

}  // namespace armor::api
