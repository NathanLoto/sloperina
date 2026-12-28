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
| **pending** | The game has yet to refresh the contact set after a paused edit. |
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

## Editing a stored point

Open **link > scene interaction > HSS editor** on 1.0.0. The editor updates the
live Hookshot or Longshot controller. Wait for an active shot to finish before
moving its storage.

| Row | Controls |
|---|---|
| **point** | D-left/right cycles through **create**, **rename** and **delete**. L on **create** copies held HSS into a new **Hook N** entry. With no held storage, the point starts at (0, 0, 0). L on **rename** opens the keyboard for the selected entry. On **delete**, press L twice to delete the selected entry. Leaving the row cancels confirmation. |
| **saved point name** | D-left/right browses saved points. L sets HSS at the selected coordinates. |
| **x**, **y**, **z** | D-left/right moves the point by one step. The editor updates the selected saved point and applies the new coordinates to live storage when the hookshot controller is available. |
| **push** | D-up/down selects **Forward**, **Backward**, **Left** or **Right**. L moves the point by one step in that direction relative to Link's facing. Y stays fixed. |
| **step** | D-left/right changes the exponent of the step in metres. It starts at 0 (1 m) and ranges from -10 to 3. Very small steps can round to the same float at the current coordinate. |
| **set HSS at Link's coordinates** | L sets the selected point and live HSS at Link's feet. If the list is empty, it creates the first point. |

Use these shortcuts with the Sloperina menu closed, including while R holds the
item wheel open. Rebind them under **settings > rebind commands > link**. Settings
migrate earlier defaults to these shortcuts and preserve custom binds.

| D-pad | Hold R + X | Hold R + X + A |
|---|---|---|
| Up | Push forward. | Create and select a new saved point at the current editor coordinates. |
| Left | Push left. | Decrease the step exponent. |
| Right | Push right. | Increase the step exponent. |
| Down | Push backward. | Set the selected point and live HSS at Link's feet, creating a point if the list is empty. |

The Up shortcut copies the selected point's coordinates, or the held point if
none is selected. With neither, it starts at (0, 0, 0). The new entry leaves the
live capsule in place.

Up to 32 names and points are saved to `sd:/sloperinaGZ/hss-points.bin`. Browsing
and deleting an entry only change the list. Coordinates are applied in the current
area. When you move a stored point with the item wheel open on 1.0.0, the editor
runs the game's collision update for that Bullet and reads its updated contact
set. If the controller cannot be refreshed there, **Contact: pending** waits
for the next gameplay physics update.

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

| Predicted contact | Meaning |
|---|---|
| **Contact: hookable** | The native ordered query at the estimated storage point selects a hookshotable material. |
| **Contact: clank** | The selected material is not hookshotable. |
| **Contact: no** | No eligible contact is predicted. |
| **Contact: unknown** | No sufficiently current or supported result. |

The prediction needs a grounded aim with the standard Hookshot. Merely holding it shows
**aim hookshot**; the first aim before a native query has been recorded shows
**fire hookshot once to initialize**. **waiting for hookshot** means the weapon hasn't passed the idle
check. Its ready byte can stay clear after
a point-blank ladder climb or a shot interrupted by falling. The predictor accepts
that idle record only if the Hookshot's validated native controller is disabled,
its Bullet mode is the normal Hookshot mode, and the usual no-storage and aim
conditions hold. No weapon state is changed. Instructions appear without the Contact prefix. The Longshot,
Force Load HSS and airborne aiming do not use this estimator. The predictor does not run a raycast in those cases.

**show predicted coordinates** displays the estimated stored point. This will be near Link,
not where the normal shot's reticle points. **show confidence** adds a separate line:

| Confidence | Meaning |
|---|---|
| **7/7 checks** | The estimated point and all six nearby axial checks agree. |
| **strong estimate** | The central query gave a resolved prediction without full seven-point corroboration. |
| **uncertain** | The central prediction is available but there is not enough support to treat it as strong (e.g. a near-surface result). |
| **mixed nearby checks** | Nearby samples have different classifications; a small change in pose can change the outcome. |
| **unavailable** | No safe central prediction. |

**Moving and rotating targets.** A moving or rotating body near the estimated
storage point can give **Contact: unknown**, even if Link holds his aim steady.
Once storage is held, **show HSS status** reads the game's live contact set.

The native stationary dispatcher tests both velocities for exact zero. The
predictor's experimental aim-only tolerance allows the stationary narrow query
when linear velocity is exactly zero and angular speed is at most 0.00001 rad/s.
Water Temple hookshot targets reported about 0.0000025 rad/s without accumulating
any yaw over more than a minute. The result normally stays unknown if the narrow
query finds contact with that body, the independent overlap finds it, or the
overlap is truncated. The exception below permits a corroborated clank estimate.
Exact stored-point diagnostic queries require both velocities to be zero.
Unsupported worlds and unreadable motion data still give unknown.

For a persistent unknown, see [rejected body logs](#diagnostic-logging).

The Water Temple target's type-8 wrapper contains a raw type-7 shape, as
confirmed by the in-game logs. Its native material lookup uses a nested
shape's key decoder and an indexed material table (not the type-9
compound-child layout). The predictor checks the wrapper, raw type, table
and live decoder before calling the native lookup; only records returned
from that table are accepted. A decoded material alone does not establish
the outcome of an actor-specific contact or a contact found using the
residual-angular approximation.

For the stationary stone test, a narrow exception permits **Contact: clank**
with **Confidence: uncertain** when all eligible ordered contacts belong to
the same type-7 body and share a decoded non-hookable material word, and the
independent central overlap includes the same selected body and key with no
conflicting external contacts. The actor-holder cast and collision component
must match verified native layouts. The native builder uses the normal material
predicate if the component is absent or its kind is not 1
(main+0x2FEE818–0x2FEE840); kind 1 can override the material test and is
still deferred. Special body kind 4 is also excluded. This does not reproduce
all subsequent actor tag and hit-response logic, and the six offset checks
are not independently corroborated for this exception. It therefore cannot
produce a strong or 7/7 confidence result. True moving bodies, hookable
materials, a missing selected key, other bodies and unreadable metadata remain
unresolved by this exception. It changes only the pre-fire estimate,
not stored-HSS detection or the actual shot.

**Water volumes (experimental).** The Kakariko Village and Water Temple logs show
that the broadphase returns the water body when the hookshot is inside water,
even when no solid surface intersects the capsule. The live processed pair
reports material 28 (Water, see COLLISION.md), zero hookshot flags, key 0,
and the type-11 shape wrapper (main+0x4BCCA38) on an actorless body with
flags 0x440. The actual shot can still miss, clank or pull on a separate wall.
Such a volume could give **Contact: unknown** in open water or hide a later solid
pair on the held readout. The predictor excludes a volume only when the verified default-material getter,
material record, body identity, shape and flags agree. The independent miss guard
uses the same test, and the held-contact HUD skips matching live pairs. Water
material by itself is not sufficient to skip a body; ordinary Water-material
triangles are not excluded. Unverified shapes keep the original behavior.
This is a read-only prediction/HUD correction, not a change to game physics.
The exception needs in-game validation in both maps.

The predictor requests one central query per game frame at all aiming speeds. For an
eligible, complete result it runs all six nearby checks in that same physics update.
There is no separate seven-point timer and no reuse of checks from an earlier frame.
The checks are offset by 2.5–3.5 cm horizontally
and 2.5–6 cm vertically, depending on the estimate's uncertainty. They test the sensitivity to
position error; 7/7 is not a guarantee or a measured percentage chance of success. The main
readout uses the central query rather than the most frequent answer from the seven checks.

With **mixed nearby checks**, hold the aim and watch **Contact** over several frames.
The nearby points can disagree even while the central answer stays steady. If the
answer keeps changing, try moving a little farther from the edge before releasing.
See [the aim trials](FINDINGS.md#916-hookshot-storage-100-read-live-in-lichii).

The native callback may skip an unavailable or invalid request; stale results are still rejected.
A very fast aim change can still outrun the result and give unknown. Holding
L or R for the item menu leaves the last eligible prediction on screen, and closing the menu
resumes checking. Changing aim or weapon invalidates a result that no longer describes the
same pose and weapon. Predictions are generally most useful on ordinary stationary surfaces,
away from boundaries.

## Drawing the hookshot hitbox

Tick **show hookshot hitbox** under **link > scene interaction** (1.0.0). The three colours
distinguish the following:

| Colour | Capsule drawn |
|---|---|
| Cyan | Live Bullet body, at its current position and rotation, from the game's shape. |
| Green | Confirmed held storage capsule. |
| Amber | The estimated release capsule when the predictor has the geometry, or the last confirmed capsule carried through a map change. |

The capsule stays visible while the L/R item wheel is open, even with
**hide world overlays over item wheel** enabled. It redraws when the editor moves
the stored point.

The checked capsule has radius 0.075 m and its two end centres are 0.20 m apart (total length
0.35 m). The stationary shape extends along world Z from its stored point, regardless of the
direction Link faces. The whole capsule matters for collision, not just the point shown by
the old **show hookshot hook** overlay. That separate overlay still draws the hook actor and
shot/aim markers. Intersection with a hookshotable surface is useful but not sufficient on
its own: other contacts, their order and actor behaviour also matter.

## Diagnostic logging

**HSS diagnostic logging** (Link > Scene interaction) is a submenu of independent,
session-only switches. With all off, the log still records ordinary storage/contact
changes, shot results and native initialization failures.

- **accuracy trials**: one numbered record per shot, including the HUD immediately before
  the shot, any recent pre-fire prediction and confidence, stored position, and whether the
  first observed flight state was outward flight or direct pull.
- **aim history logs**: while aiming at a fresh storage setup, records every distinct game
  frame's camera pitch/yaw, Link's feet, both weapon bone positions, estimated point and
  movement, displayed contact/confidence, query centre/age/drift, batch status and counts
  of matching and different surrounding probes. Links the segment to the setup shot ID.
  Enable together with accuracy trials; leave native collision logs off for normal tests.
- **aim and pose logs**: release pose, weapon data and estimated versus actual stored point.
- **held contact logs**: additional live contact and shape details.
- **storage transition logs**: controller changes, including across area loads.
- **native collision logs**: verbose native physics queries, material and exact stored-point
  comparisons. Not needed for accuracy trials.
- **rejected body logs**: focused motion-validation failures from the central ordered
  query. Reports the body ID, exact velocity reads/flags, best-effort actor name,
  shape candidate vtables, the full copied 3x4 transform, raw body bounds and the
  preceding unordered overlap's matching-hit count. At most two distinct bodies
  per central query are copied; repeated IDs are logged at 15-frame intervals.
  No new native query or geometry accessor is called on rejected bodies, and
  prediction decisions remain unchanged. The bounds' float interpretation and
  shape candidate are diagnostic only, not validated collision geometry. An
  unordered overlap with no matching hit is not permission to skip the body.
  Enable this alone (optionally with aim history) near a persistent unknown surface.
  For a sampled direct contact with a type-8 wrapper, `HSS mesh contact` records
  the raw type, native shape key, decoded material, whether it matches the
  ordered contact, and the actor/motion gates. `HSS mesh lookup` gives the
  nested shape type, material count and lookup gate (0 not attempted; 1
  shape; 2 key; 3 metadata; 4 table; 5 inner shape; 6 dispatcher; 7 returned
  record; 8 complete). A material-only match is not a confirmed prediction.
  The `HSS rejected transform` line gives the row-major rotation and translation
  as twelve exact IEEE-754 float words, plus the frame, body ID, binding epoch,
  and rigid-transform validation result. Compare samples of the same body and
  epoch over time to distinguish actual orientation changes from residual
  angular velocity. This samples the collision pose, not a proven center of mass.
  It only samples bodies rejected by motion validation.
  The same option logs `HSS angular tolerance` for central queries that passed
  the experimental angular gate, including any later rejection or contact veto.
  `HSS stationary contact` identifies the selected residual mesh: `actorRoute`
  is 0 unknown, 1 no component, 2 material kind, 3 override kind, 4 special
  body, 5 unverified holder, 6 unverified actor lifetime, 7 unreadable body
  metadata, 8 unverified component, 9 unreadable kind, or 10 changed identity.
  `candidate` means all eligible ordered pairs passed the material/actor gate;
  `accepted` means the independent central overlap also agreed.

For an accuracy test, turn on the two HSS displays, initialize the predictor with a normal
shot, then enable **accuracy trials** alone. Aim, obtain HSS, wait for the held contact to
settle, and fire again without moving or changing areas. Once that shot ends, open
**mark last accuracy shot** and select the independently observed outcome: hookable (pull
from storage), clank, or no contact. Select **observed no HSS** for an ordinary shot known
not to use stored HSS, and **discard last trial** for ambiguous tests. Do not use the HUD's
label as the observation. Mark the activation shot, not the setup shot, before firing
again. The game can distinguish direct pull from outward flight, but outward flight by
itself does not distinguish a clank from no contact. Unmarked shots are not included in
three-class accuracy or presence accuracy; a separate automatic two-class check compares
first flight state to the reported contact, restricted to detected storage.

Run `python3 tools/replay_hss_accuracy.py path/to/log.txt` (multiple logs may be passed)
to get separate presence, held contact, and predictor scores, a confidence breakdown,
and coverage (unknown/unavailable results are not counted as correct or incorrect).
When aim history is available, the replay also compares the final prediction, most frequent
contact, highest-confidence contact (an experimental rank, not a probability) and last
three-frame stable contact. It considers only a contiguous suffix before release within
0.02° of both final camera angles and 1 mm of final Link position, without filtering out
weapon-bone or estimator motion. The first 15 stationary frames are discarded;
at least three remaining frames are required. Adjust this analysis-only period with
`--settle-frames N`. Each scored setup contributes once to the combination of
confidence levels shown after settling, using the actual last pre-fire forecast.
Unavailable confidence is tracked separately, not treated as a confidence level.
A tie for most frequent contact is unclassified.
The replay links the setup and activation by shot ID, excludes incomplete/discarded
shots and skips cross-map pairs. Do not mix accuracy trials involving movement between
setup and activation with stationary wall tests; the current display may legitimately
change with the world, while the predictor describes the setup.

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
- Toggle each diagnostic group independently; verify accuracy trials can be recorded and
  labeled without verbose traces, and the predictor still runs with logging off. Restart and verify that display settings are retained while the
  force modes and diagnostics return to off.

These checks distinguish actual shot behaviour from a predicted contact. Neither agreement
on a small test set nor seven matching nearby checks proves every future HSS will work.
