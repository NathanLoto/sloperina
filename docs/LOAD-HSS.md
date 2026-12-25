# Hookshot storage tools

The HSS tools live under **link > actions** and **link > scene interaction**.
All new tools and optional display settings are off with fresh settings. Display
choices are saved in `settings.ini`; the two force modes and diagnostic logging are session-only.

## Force Load HSS (1.0.0)

1. Under **link > actions**, enable **force load hookshot storage**.
2. Fire the Hookshot or Longshot. The mod records Link's starting position
   and taps B once if the hook extends, shortening the setup shot.
3. After the shot ends, storage is set at the recorded position. The next shot
   uses it normally, without an automatic B press or damage.

No game save is loaded or written. The original **force hookshot storage** tool
remains available; selecting either force mode disables the other.

## Held storage and contact

Under **link > scene interaction** enable **show HSS status**. It shows:

- **Have HSS: no** (red), **yes** (green), **?** (amber, not verifiable), or
  **carried** (amber, previously confirmed but not presently verifiable).
- **Contact: hookable**, **clank**, **no**, or **unknown / ?** on 1.0.0,
  depending on the live native contact set. A contact classification
  is not proof that the subsequent shot will pull Link.
- **show stored coordinates**, optionally, displays the last confirmed or live
  stored X, Y and Z.

The display works with natural storage and either force tool. A scene
transition can make the live record unavailable; the saved capsule and position
can be shown while it is carried, but contact is not copied from the old scene.
Fresh contact is read when native storage is confirmed again. Using the stored
shot clears the retained geometry.

## Pre-fire HSS predictor (experimental, 1.0.0)

Enable **HSS predictor** in **link > scene interaction**. Fire the standard
Hookshot normally once to initialize the native query binding. Aim it while
grounded, without already-held storage. The predictor samples the estimated
release point, using the native stationary capsule query, and displays
**success**, **clank**, **miss**, or **unknown**. Force Hookshot Storage is
optional. The predictor is not calibrated for Longshot or Force Load HSS.

- **show predicted coordinates** displays the estimated storage position.
- **show confidence** reports strong estimate, 7/7 checks, uncertain, mixed
  nearby checks, or unavailable. This is an internal consistency measure,
  not a statistical probability.

Holding the weapon without aiming does not run the prediction. The latest
eligible prediction stays visible during the L/R item menu and resumes when
aiming continues. If query results are missing or stale, or the relevant
identity changes, the predictor reports unknown or a missing prerequisite
rather than falling back to a raycast. Boundaries, moving or actor-specific
targets and rapid aim movement can be less reliable than static walls.

## Hookshot hitbox

Enable **show hookshot hitbox** to view the native capsule (1.0.0):
cyan is the live body, green is stored HSS, and amber is the predicted
stationary capsule when the predictor has verified geometry. Stored
geometry can remain visible across scene changes, though a carried position
does not guarantee the same contact in the new scene. The separate
**show hookshot hook** marker remains available.

## HSS diagnostic logging

Under **link > scene interaction**, enable **HSS diagnostic logging** only
when collecting detailed data for debugging or log replay. It is off by
default and resets on restart. Ordinary logs still include storage and
contact changes, shot results, synthetic storage writes and initialization
failures. The toggle controls verbose aim, raw collision, material, overlap,
transition and confidence traces; it does not change collision queries, the
predictor, its HUD or hitbox visualization.

## Build and test

Follow [BUILDING.md](BUILDING.md) and [INSTALLATION.md](../INSTALLATION.md).
The native query changes the patch ABI: install the rebuilt module and both
matching IPS patches together. This is not a ROM distribution; all tools
operate on the user's own game.

Manual checks on game 1.0.0:

1. Start with fresh settings and confirm the HSS tools are off. Enable the
   status and optional coordinates; get natural HSS on a known hookable
   wall and use it. Test a non-hookable wall and empty space as well.
2. Enable Force Load HSS, fire once and verify the cancelled setup stores
   Link's starting point without damage. Fire again to use it.
3. Enable the predictor with the normal Hookshot and force settings off.
   Aim before the first shot (initialization message), fire normally, then
   aim at a hookable wall, a plain wall and empty space. Repeat with Force
   Hookshot Storage, and compare against the stored contact and actual shot.
   Sweep across a boundary, including fast aiming. Check optional details.
4. Open and close the L/R item menu without moving the aim, then move it
   and verify that the prediction refreshes.
5. Hold HSS through a scene transition, inspect the carried/live status
   and capsule, and consume the stored shot. If contact is not verifiable,
   the view must not present the previous area's contact as current.
6. Check the regular menu layout, input display, and other overlays.
   Restart and verify that chosen display settings are retained.

The desktop tests model the game data and query guards. They do not execute
the native game engine. Rebuild and test in the emulator before distributing.
