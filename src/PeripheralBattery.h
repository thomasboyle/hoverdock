#pragma once

#include "PeripheralBatteryPolicy.h"

#include <Windows.h>

#include <cstdint>
#include <string>

// Ultra-low-resource wireless peripheral & Apple AirPods battery monitor.
//
// Collects battery percentages from:
// 1. Connected Apple AirPods / Beats via Apple Accessory Protocol (RFCOMM
//    UUID 74ec2172-0bad-4d01-8f77-997b2be0722a) for exact 1% Left/Right/Case
//    and charging telemetry.
// 2. Passive BLE Apple Continuity Proximity Pairing (Company ID 0x004C,
//    type 0x07) via WinRT BluetoothLEAdvertisementWatcher for AirPods L/R/Case
//    even when AAP isn't open or when the charging case lid is opened nearby.
// 3. Windows PnP DEVPKEY_Bluetooth_Battery (HFP + BLE Battery Service) across
//    connected Bluetooth Classic & LE peripherals (mice, keyboards, headsets,
//    speakers, gamepads, styluses, AirPods).
// 4. Direct WinRT BLE GATT Battery Service (0x180F / 0x2A19) fallback for
//    connected BLE peripherals whose PnP battery key is not populated.
// 5. 2.4 GHz wireless Xbox controllers via XInputGetBatteryInformation.
//
// Resource discipline:
// - Does NOT start a thread or BLE watcher until the Battery tile or page is
//   visible.
// - Parks at 0% CPU (stops BLE watcher & closes AAP sockets) whenever Quick
//   Settings is closed.

// Notify the battery engine about Quick Settings visibility so it scales its
// cadence (0 ms = sleep when closed; ~5 s when Home tile is visible; ~3 s +
// active AAP/BLE when Battery page is open). Posts notifyMsg to notifyHwnd
// whenever the published snapshot changes.
void UpdatePeripheralBatteryActivity(HWND notifyHwnd, UINT notifyMsg,
    bool homeTileVisible, bool batteryPageOpen) noexcept;

// Copy the latest published wireless peripheral battery snapshot.
// Returns false if the monitor has not initialized yet.
bool LatestPeripheralBatterySnapshot(peripheral_battery::PeripheralBatterySnapshot& out);

// Trigger an immediate refresh (e.g. user clicked "Refresh" on Battery page).
void TriggerPeripheralBatteryRefresh() noexcept;

// Stop the BLE watcher, close AAP sockets, and shut down the worker thread.
void ShutdownPeripheralBattery() noexcept;
