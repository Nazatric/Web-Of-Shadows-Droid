# 04: Touch sensitivity, deadzone compensation and camera feel

> **Primary RE Discovery:** `REA/11_CAMERA_SENSITIVITY_AND_MOVEMENT.md` (`[OBSERVED]` directly from `game/default.xex`).

---

## 1. Root cause of sluggish touch feel (`[OBSERVED]` in `default.xex`)

Inside **`XenonPad::NormalizeStickAxis`** (`0x8290AA58`, called via `XenonPad` vtable `0x82075BFC` slot `+0x44` = `0x8290AAE8`):
- **Hardcoded deadzone:** `±7000.0f` (`0x82075BDC` / `0x82075BD8`) → **`21.4%` of stick travel thrown away!**
- **Output scale:** `0.00003881f` (`0x82075BD4` ≈ `1 / (32767 - 7000)`).
- **`InputMgr::ReadDevice`** (`0x8288BEB0`): clamps final axes to `[-1.0, +1.0]`, digital threshold `-0.75f` (`0x82008DBC`).

---

## 2. Pre-compensation in `src/touch/state.cpp` (no physical gamepad impact) `[PLANNED]`

```cpp
// Pre-compensates Xbox 360's ±7000 deadzone ONLY for touch-synthesized stick values.
inline int16_t ApplyGameDeadzonePrecomp(float v, bool compensate) {
  constexpr float kGameDeadzone = 7000.0f; // [OBSERVED] 0x82075BDC in default.xex
  constexpr float kMaxAxis = 32767.0f;
  float mag = std::fabs(v);
  if (mag < 1e-4f) return 0;
  mag = std::min(mag, 1.0f);
  float out = compensate
      ? (kGameDeadzone + mag * (kMaxAxis - kGameDeadzone))
      : (mag * kMaxAxis);
  return static_cast<int16_t>(std::copysign(std::round(out), v));
}
```

| Touch Input `v` | Today (No Pre-Comp) | With Pre-Comp | Game Sees (`0x8290AA58`) |
| :---: | :---: | :---: | :---: |
| `0.00` | `0` | `0` | `0.00` |
| `0.05` | `1638` → **ZEROED!** | `8288` | **`+0.05`** (butter-smooth micro-aim!) |
| `0.15` | `4915` → **ZEROED!** | `10865` | **`+0.15`** |
| `0.50` | `16384` | `19884` | **`+0.50`** |
| `1.00` | `32767` | `32767` | **`+1.00`** |

---

## 3. Floating left joystick for movement and QTE orbits `[PLANNED]`

- **Zone:** `Zone{0.00f, 0.24f, 0.44f, 0.96f}` (clears top-left Minimap and bottom-right Portrait).
- **Modes (`touch.stick_mode`):** `auto` (default, appears under thumb), `faint`, `fixed`.
- **Curves (`touch.stick_curve`):** `linear` (`m`), `balanced` (**default**, `0.7*m + 0.3*m^2`), `precise` (`m^1.6`).
- **Inner touch deadzone (`touch.deadzone`):** lower default from `0.18` → **`0.06`** when `deadzone_compensate = true`.
- **Outer origin follow:** if thumb pulls `> 1.25×` stick radius, gently slide base toward thumb so player never loses direction mid-swing.
- **Auto-sprint conflict guard (`touch.auto_sprint`):** suppress the automatic `LB` hold from auto-sprint whenever:
  1. `active_qte.count > 0` (never corrupt a QTE), or
  2. `kGroundCombat` (so `auto_sprint` never accidentally triggers `LB + X/Y/B` Special Attacks during a normal combo!).
- **Dual-Suit Stick Art:** Uses `BLUE/joy bg.png` + `BLUE/knob joystcik.png` (Classic) and `RED'S/joy bg.png` + `RED'S/joy knob.png` (Symbiote) with `_pressed` swaps!

---

## 4. Drag-anywhere right camera (no stiff right stick) `[PLANNED]`

- **Active Zone:** All screen area not claimed by a visible button, Left Stick, or active QTE halo.
- **DPI Normalization:** Scale `dx, dy` by display DPI (fallback `min(w, h)`) so camera turn speed matches across phones and tablets.
- **Velocity Curve:** 1:1 slow aiming; gentle flick boost capped at `1.65×` for crisp `180°` turns.
- **Context Multipliers:**
  - Standard: `touch.camera_sensitivity` (`0.50–4.00`, default `1.25`)
  - Web-Swinging: `touch.swing_camera_sensitivity` (`0.50–2.00`, default `1.10`)
  - Car Throw Aim: `0.80×` damped
  - Lock-On (`LT` held): horizontal flick emits `120 ms` `RS` target-switch pulse!
- **Double-Tap Empty Sky:** Emits `R3` **Center Camera** (`touch.double_tap_recenter = true`).
- **Multi-Touch Independence:** Camera finger ID never resets or steals input from `attack`, `swing`, `lstick`, or QTE prompts (`ST[2]` dual-stick spawns its own temporary `RS` halo that yields immediately when QTE clears).
- **Smoothing & Clean Zeroing:** `~12 ms` tau exponential smoothing, `40 ms` release decay, snapped cleanly to `0` at threshold (zero drift).

---

## 5. New settings keys (`src/touch/settings.h`) `[PLANNED]`

| Key | Type | Default | Range / Values |
| :--- | :---: | :---: | :--- |
| `touch.smart_morph` | `bool` | `true` | `true / false` |
| `touch.deadzone_compensate` | `bool` | `true` | `true / false` |
| `touch.stick_curve` | `string` | `"balanced"` | `linear`, `balanced`, `precise` |
| `touch.swing_camera_sensitivity` | `f64` | `1.10` | `0.50 – 2.00` |
| `touch.double_tap_recenter` | `bool` | `true` | `true / false` |
| `touch.qte_assist_highlight` | `bool` | `true` | `true / false` |
| `touch.qte_chord_button` | `bool` | `true` | `true / false` |
| `touch.qte_stick_assist` | `bool` | `true` | `true / false` (forgiving circular drag for `ST[0/1/2/7]` CW/CCW QTEs) |
| `touch.special_wheel` | `bool` | `true` | `true / false` |
| `touch.icon_theme` | `string` | `"auto_suit"` | `auto_suit` (`BLUE/`↔`RED'S/`), `classic`, `symbiote` |
