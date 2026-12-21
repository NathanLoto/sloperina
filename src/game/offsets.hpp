#pragma once

#include "core/types.hpp"

// Object-relative (struct member) offsets that are identical in every supported game build.
// Main-binary addresses stay per-build in builds.hpp.
namespace gz::game::off {

// Actor -> component table pointer; components are pointers at these offsets in that table.
inline constexpr u32 kActorComponents = 0x270;
inline constexpr u32 kCompBase = 0x2B8;    // life / hit / fall (FINDINGS: "Life")
inline constexpr u32 kCompPlayer = 0x358;  // player: restart point, JS height, Nayru, ground flags
inline constexpr u32 kCompProbe = 0x460;   // ground-map probe

// Actor fields.
inline constexpr u32 kActorName = 0x20;      // pointer to its name (a C string)
inline constexpr u32 kActorHomePos = 0x2EC;  // Vec3
inline constexpr u32 kActorPos = 0x31C;      // Vec3 position (the feet)
inline constexpr u32 kActorRot = 0x328;      // 3x3 f32 rotation (row-major)

// Base (life / hit) component fields.
inline constexpr u32 kBaseHitLevel = 0x2D1;  // u8 requested hit reaction (2 = small, 4 = huge)

// Player component fields.
inline constexpr u32 kPlayerJsHeight = 0x18E8;  // f32

// Ground-map probe component fields (FINDINGS 9.8).
inline constexpr u32 kProbeCPoint = 0xBA0;  // Vec3 last contact point
inline constexpr u32 kProbeCHit = 0xBBC;    // u8 contact flag
inline constexpr u32 kProbeCPhase = 0x1160;  // s32 ray phase 0..9: which of the 64 rays run

// Actor starter-actor -> handle entry pointer.
inline constexpr u32 kActorHandleEntry = 0x1B0;
// Offset of the starter request mutex inside the event request object.
inline constexpr u32 kEventReqStarterMtx = 0x1918;
// Event manager -> flow list.
inline constexpr u32 kEventFlows = 0xEB8;
// Camera component slot inside the player camera holder.
inline constexpr u32 kPlayerCameraComponent = 0x360;
// Camera state block inside the camera component.
inline constexpr u32 kPlayerCameraState = 0x5B8;
// UI screen -> name string pointer.
inline constexpr u32 kUiScreenName = 0x178;
// UI screen -> phase value.
inline constexpr u32 kUiScreenPhase = 0x1A4;
// Message window (UI screen "MessageDialog_00") fields (FINDINGS 9.48).
inline constexpr u32 kMsgDlgState = 0x2F8;    // u32: 12 closed, 2 typing, 3 waiting, 6 turning, 5/4 choice
inline constexpr u32 kMsgDlgCursor = 0x1AC;   // u32: choice cursor in the low byte
inline constexpr u32 kMsgDlgMessage = 0x4B8;  // char*: "EventFlowMsg/<file>:<label>"

// Link's state for remote status and trace.
inline constexpr u32 kLinkVelocity = 0x388;      // Link actor: Vec3, units a second
inline constexpr u32 kPlayerZrItem = 0x7D0;      // player component: i32 item on ZR (-1 none)
inline constexpr u32 kPlayerHeldKind = 0x7D8;    // player component: i32 item in hand
inline constexpr u32 kPlayerLockState = 0x1C74;  // player component: i32, 2 with a target, 3 without
inline constexpr u32 kPlayerOnGround = 0x13D0;   // player component: bit 0
inline constexpr u32 kCompActions = 0x188;       // Link's action table component
inline constexpr u32 kActionMainSlot = 0x1C0;    // action table -> main action
inline constexpr u32 kActionWeaponSlot = 0x1C8;  // action table -> weapon action
inline constexpr u32 kActionId = 0x4C;           // action -> i32 id (40 Wait, 1 Walk, 57 Drawn...)

}  // namespace gz::game::off
