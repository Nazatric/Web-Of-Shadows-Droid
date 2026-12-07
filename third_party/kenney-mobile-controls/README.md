# Kenney Mobile Controls (CC0)

Touch control sprites by Kenney (https://kenney.nl), from the "Mobile Controls" set of the
Game Input family: translucent button, D-pad and joystick shapes, gold highlight overlays for the
pressed state, and white glyph icons (button letters, arrows, shield, target, pause, ...).

License: Creative Commons Zero, CC0 1.0 (https://creativecommons.org/publicdomain/zero/1.0/).
No attribution is required; it is given anyway. See LICENSE.txt.

## Provenance

kenney.nl is not reachable from the build sandbox, so the files were taken from the GitHub
mirror of Kenney's CC0 assets, https://github.com/shorepine/kenney, folder
`ui/Mobile Controls/Sprites/` (the mirror's root LICENSE.txt carries Kenney's CC0 notice).
Only the 2x ("Large") renders of three folders are vendored here, renamed to plain file names:

| Mirror folder                 | Contents                                          |
| ----------------------------- | ------------------------------------------------- |
| `Style A/Large (2x)`          | the shapes, 128 px buttons, 256 px pads and D-pads |
| `Highlights A/Large (2x)`     | the gold pressed-state outlines that match them    |
| `Icons/Large (2x)`            | 96 px white glyphs                                 |

Left out of Style A: the square and polygon joystick sets (the circle set is the default and the
hexagon set the alternate; the two would only have enlarged the atlas). Nothing was redrawn,
recoloured or resized; the pixels are Kenney's.

## Use

`scripts/touch/make_touch_atlas.py` packs every PNG here into `src/touch/kenney_atlas.png` and
writes the sprite table `src/touch/kenney_sprites.cpp` (sprite name = file name without the
extension). The overlay draws them with `src/touch/sprites.cpp`.

## Sprites

Shapes: `button_bean`, `button_circle`, `button_circle_wide`, `button_diamond`,
`button_diamond_wide`, `button_hexagon`, `button_hexagon_wide`, `button_square`,
`button_square_wide`, `direction_left`, `direction_right`, `dpad`, `dpad_separate`, `dpad_small`,
`dpad_element_north/south/east/west`, `joystick_circle_pad_a..d`, `joystick_circle_nub_a..c`,
`joystick_hexagon_pad_a..d`, `joystick_hexagon_nub_a..c`; each with a `_highlight` twin
(except the nub letter variants, which share `joystick_circle_nub_highlight` and
`joystick_hexagon_nub_highlight`).

Touch gestures (from `kenney_input-prompts_1.5.zip`, `Touch/Vector/`, the same CC0 pack):
`touch_tap`, `touch_tap_double`, `touch_tap_hold`, `touch_swipe_left`, `touch_swipe_right`,
`touch_swipe_up`, `touch_swipe_down`, `touch_hand_open`, `touch_two`. The overlay uses them for the
touch-mode contextual prompts (select, skip, back, save, prev/next, pause) so a player holding only
the phone never sees a gamepad letter.

Icons: `icon_arrow`, `icon_arrow_curved`, `icon_arrow_rotate`, `icon_burst`, `icon_button_a/b/l/r/x/y`,
`icon_checkmark`, `icon_cog`, `icon_cross`, `icon_crosshair`, `icon_fire`, `icon_hand`, `icon_jump`,
`icon_key`, `icon_lock`, `icon_menu`, `icon_microphone`, `icon_money`, `icon_music`,
`icon_music_disabled`, `icon_pause`, `icon_pedal`, `icon_pedal_brake`, `icon_play`, `icon_save`,
`icon_search`, `icon_shield`, `icon_size_larger`, `icon_size_smaller`, `icon_skull`, `icon_sound`,
`icon_sound_disabled`, `icon_star`, `icon_steering_wheel`, `icon_sword`, `icon_talk`, `icon_target`,
`icon_wrench`.
