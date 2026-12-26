# Hookshot storage tools

HSS (hookshot storage) is the state in which the next hookshot shot can use a point left by a
previous shot. The mod can give HSS, show the point and its contact with the world, predict HSS
while aiming, and draw the hookshot's collision capsule. See [findings, 9.16](FINDINGS.md#916-hookshot-storage-100-read-live-in-lichii)
for the layouts and native collision code behind the tools.

The new native tools were checked on game **1.0.0**. They are not predictions for 1.1.1. The
older shot-history status and hook marker remain available on the other supported build.
The display options are off with fresh settings and are saved in `settings.ini`. Both force
tools and HSS diagnostic logging start off each time the game starts.

## Getting storage

Under **link > actions**:

| Item | Setup | Stored point |
|---|---|---|
| **force hookshot storage** | Fire the Hookshot or Longshot. The mod gives Link the bomb's hit as the shot begins, before flight (the original force HSS tool). | The point left by interrupting the ordinary hookshot shot. |
| **force load hookshot storage** | Fire the Hookshot or Longshot. The mod remembers Link's feet at the start, presses B once when the hook flies out, and sets HSS after the cancelled shot has finished. | Link's feet at the start of the setup shot. |

Fire the same weapon a second time to use the held point. The force tools leave that shot
alone. Enabling one disables the other. Both are available on 1.0.0.

**Force Load HSS** reproduces the storage ordinarily obtained by loading a save two frames
after releasing the hookshot button. It does not load a save, give damage, or teleport Link.
The notice **load HSS set** gives the stored X, Y and Z. The regular game's Load HSS still works
with both force tools off.

For example, get Load HSS on an ordinary floor, move away, then fire again: the stored point
stays where it was set, and the floor ordinarily gives a clank. At a ledge whose wall is
hookshotable the capsule at the feet can instead overlap that wall and give a pull. There can
also be no contact, particularly when the stored point is in the air. The point by itself does
not guarantee a pull.

## Showing HSS and contact

Under **link > scene interaction**, tick **show HSS status**. It checks both weapons for held
storage. Storage and contact are different things: the point can still be stored when there is
nothing for the hookshot to grab there.

| Readout | Meaning |
|---|---|
| **Have HSS: yes** (green) | Held storage confirmed. |
| **Have HSS: no** (red) | No held storage detected. |
| **Have HSS: ?** (amber) | Cannot verify the state at present. |
| **Have HSS: carried** (amber) | Previously confirmed storage whose native state cannot presently be verified. |

On 1.0.0 the contact line reads the stored Bullet's current contact set:

| Contact | Meaning |
|---|---|
| **hookable** | The classified material has a hookshotable flag; a pull is expected on the tested ordinary surfaces. |
| **clank** | Contact with a material lacking the hookshotable flags; normally a dink. |
| **no** | The native contact set is empty. |
| **unknown** | The contacts or material cannot be verified. |

Tick **show stored coordinates** to see the actual stored X, Y and Z (metres). The status
works for natural HSS, legitimate two-frame Load HSS and either force tool. With status on,
the notices and ordinary log distinguish **direct pull** (the shot skipped outward flight)
from **normal flight** (it did not). The latter can include a dink or miss.

The contact is read where HSS is held, not along Link's current aim. At a boundary, several
surfaces may touch the capsule; the held display uses the first processed pair. Some enemies
have different pull behaviour from ordinary walls: a clank displayed on an Iron Knuckle
can still give a direct pull.

When Link changes areas, HSS need not be consumed. The point and capsule are retained while the
native record is unavailable. On return to live storage the contact line is calculated again
using contacts in the current area. The old contact is never carried over as if it were current.

## Predicting HSS before the shot

Under **link > scene interaction**, tick **HSS predictor**. Use the standard Hookshot on
1.0.0:

1. Fire the hookshot once to initialize the native collision query.
2. Stand on the ground, with no HSS held, and aim without releasing the button.
3. Move the aim around until the estimated storage capsule overlaps the intended surface.
   Release the shot to perform the setup in the usual way, or use the original force hookshot
   storage tool. The predictor works with that force tool either on or off.

The predictor answers what the contact would be *if the release gives HSS*. It does not make
ordinary hookshot shots into HSS, predict where the normally fired hook will travel, or predict
whether a manual interruption will be timed correctly.

| HSS aim | Meaning |
|---|---|
| **success** | The native ordered query at the estimated storage point selects a hookshotable material. |
| **clank** | The selected material is not hookshotable. |
| **miss** | No eligible contact is predicted. |
| **unknown** | No sufficiently current or supported result. |

The prediction needs a grounded aim with the standard Hookshot. Merely holding it shows
**aim hookshot**; the first aim before a native query has been recorded shows
**fire hookshot once to initialize**. The Longshot, Force Load HSS and airborne aiming do not
use this estimator. The predictor does not run a raycast in those cases.

**show predicted coordinates** displays the estimated stored point. This will be near Link,
not where the normal shot's reticle points. **show confidence** adds a separate line:

| Confidence | Meaning |
|---|---|
| **7/7 checks** | The estimated point and all six nearby axial checks agree. |
| **strong estimate** | The central query gave a resolved prediction without full seven-point corroboration. |
| **uncertain** | The central prediction is available but there is not enough support to treat it as strong (e.g. a near-surface result). |
| **mixed nearby checks** | Nearby samples have different classifications; a small change in pose can change the outcome. |
| **unavailable** | No safe central prediction. |

The nearby checks are only run while the aim is steady. They are offset by 2.5–3.5 cm horizontally
and 2.5–6 cm vertically, depending on the estimate's uncertainty. They test the sensitivity to
position error; 7/7 is not a guarantee or a measured percentage chance of success. The main
readout uses the central query rather than the most frequent answer from the seven checks.

The query updates every six frames while steady, every three while moving and every frame while
moving quickly. A very fast aim change can still outrun the result and give unknown. Holding
L or R for the item menu leaves the last eligible prediction on screen, and closing the menu
resumes checking. Changing aim or weapon invalidates a result that no longer describes the
same pose and weapon. Predictions are generally most useful on ordinary stationary surfaces,
away from boundaries. Moving targets and enemies, in particular, are not fully resolved.

## Drawing the hookshot hitbox

Tick **show hookshot hitbox** under **link > scene interaction** (1.0.0). The three colours
distinguish the following:

| Colour | Capsule drawn |
|---|---|
| Cyan | Live Bullet body, at its current position and rotation, from the game's shape. |
| Green | Held storage capsule, or the last confirmed stored geometry carried through a map change. |
| Amber | Stationary capsule placed at the estimated release point, when the predictor has the geometry. |

The checked capsule has radius 0.075 m and its two end centres are 0.20 m apart (total length
0.35 m). The stationary shape extends along world Z from its stored point, regardless of the
direction Link faces. The whole capsule matters for collision, not just the point shown by
the old **show hookshot hook** overlay. That separate overlay still draws the hook actor and
shot/aim markers. Intersection with a hookshotable surface is useful but not sufficient on
its own: other contacts, their order and actor behaviour also matter.

## Diagnostic logging

**HSS diagnostic logging** is for gathering detailed HSS traces, not needed for regular
practice. With it off, the log still records storage and contact changes, shot results,
synthetic storage writes and native initialization failures. With it on, the additional
aim, material, contact, overlap, confidence and transition traces are available. When the
predictor is enabled, it can also make diagnostic comparisons at confirmed stored points to
separate collision-query errors from estimation errors. Turning logging off disables those
extra comparisons, not the actual predictor.

## Source and verification

The mechanics and native offsets found through testing and disassembly are in
[findings, 9.16](FINDINGS.md#916-hookshot-storage-100-read-live-in-lichii). The main code is in
`src/features/link/hsstore.cpp` (the tools, shot tracking and display) and
`src/game/hookshot.cpp` (live storage, contact set and capsule). The pre-fire estimator
and native collision query are in `src/game/hss_release_pose.hpp` and
`src/game/hss_native_predictor.cpp` with their supporting headers.

The release-pose fit can be checked with `tools/fit_hss_release_pose.py`; logs can be
replayed with `tools/replay_hss_prediction.py` and the ordered contact comparison tool.
`tools/verify_hss_native_material.py`, `tools/verify_hss_contact_order.py` and
`tools/verify_hss_native_patch.py` verify the corresponding native code or observer stubs
against a locally supplied executable/patch as appropriate. The desktop tests cover the
mod's state and query logic, not the execution of the game's physics.

Follow [BUILDING.md](BUILDING.md) and [INSTALLATION.md](../INSTALLATION.md). When installing
a build containing native observer changes, install the module and both matching IPS
patches together: the module checks the observer patch ABI.

### Manual checks (game 1.0.0)

- With fresh settings, check that the force modes, HUDs and logging start off. Enable the
  status and get natural HSS on a known hookable wall. Compare the contact and coordinates
  before the shot with the actual pull. Repeat with an ordinary wall and empty space.
- Test Force Load HSS: the first shot should be cancelled without damage or a reload, the
  stored point should be at Link's starting feet, and the next shot should be left alone.
  With both force modes off, also get legitimate Load HSS via a save load two frames after
  release. Check that the status and point appear once the reload settles, and that an
  ordinary reload without the glitch does not report held storage.
- Test the predictor with both force tools off, including first aim before firing, normal
  initialization, merely holding the weapon, and aiming again. Compare successive
  predictions with stored contact and direct-pull observations. Repeat with Force HSS on,
  sweep across boundaries and change aim speed. Test the optional coordinates and confidence.
- Open/close the L/R item menu without advancing the game, then resume aiming. The last
  valid result should remain visible and refresh when the aim moves.
- Carry HSS between Death Mountain Trail and Death Mountain Crater and back. Check that
  the stored capsule and coordinates survive, the contact corresponds to the current area
  when verified, and using the stored shot clears the held display.
- Compare cyan live, green stored and amber predicted capsules, including aiming at a wall
  from different directions. Check the original hook marker, menu layout, input display
  and other overlays still work.
- Toggle diagnostic logging, check that detailed traces are absent when off and that the
  predictor still runs. Restart and verify that display settings are retained while the
  force modes and diagnostics return to off.

These checks distinguish actual shot behaviour from a predicted contact. Neither agreement
on a small test set nor seven matching nearby checks proves every future HSS will work.
