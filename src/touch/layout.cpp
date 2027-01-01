#include "touch/layout.h"

#include <algorithm>
#include <cmath>

#include "touch/json.h"

namespace wos::touch {

namespace {

template <typename T>
T Clamp(T value, T lo, T hi) {
  return std::max(lo, std::min(hi, value));
}

float ClampedUnit(const json::Value& v, float fallback) {
  if (!v.IsNumber()) {
    return fallback;
  }
  return Clamp(static_cast<float>(v.AsNumber()), 0.0f, 1.0f);
}

Control MakeBtn(const char* id, const char* label, uint16_t button, float x, float y, float radius,
                const char* icon, ControlKind kind = ControlKind::kButton) {
  Control c;
  c.id = id;
  c.label = label;
  c.kind = kind;
  c.button = button;
  c.x = x;
  c.y = y;
  c.radius = radius;
  c.opacity = 1.0f;
  c.visible = true;
  c.sprite = icon;
  return c;
}

}  // namespace

const Control* Layout::Find(std::string_view id) const {
  const auto it = std::ranges::find(controls, id, &Control::id);
  return it == controls.end() ? nullptr : &*it;
}

Control* Layout::Find(std::string_view id) {
  const auto it = std::ranges::find(controls, id, &Control::id);
  return it == controls.end() ? nullptr : &*it;
}

StickMode ParseStickMode(std::string_view text) {
  if (text == "faint" || text == "always_faint") {
    return StickMode::kFaint;
  }
  if (text == "fixed") {
    return StickMode::kFixed;
  }
  return StickMode::kAuto;
}

const char* StickModeName(StickMode mode) {
  switch (mode) {
    case StickMode::kFaint:
      return "faint";
    case StickMode::kFixed:
      return "fixed";
    case StickMode::kAuto:
    default:
      return "auto";
  }
}

const char* GameplayContextName(GameplayContext ctx) {
  switch (ctx) {
    case GameplayContext::kAirborne:
      return "Airborne";
    case GameplayContext::kCombat:
      return "Combat";
    case GameplayContext::kWall:
      return "Wall";
    case GameplayContext::kWallCombat:
      return "Wall Combat";
    case GameplayContext::kInteraction:
      return "Interaction";
    case GameplayContext::kAllies:
      return "Allies";
    case GameplayContext::kQte:
      return "QTE";
    case GameplayContext::kStory:
      return "Story";
    case GameplayContext::kDefault:
    default:
      return "Default";
  }
}

// Official v7 tight curved AAA thumb-arc layout:
// - 100% clear top-right Combo Counter / Red-Blue meter zone (x > 0.65, y < 0.34).
// - 100% clear bottom-right Spider-Man portrait zone (x > 0.72, y > 0.80).
// - Zero duplicate left-side wall/sprint buttons; climb cleanly shares shield's inner-upper slot.
Layout DefaultLayout() {
  Layout layout;
  layout.version = kCurrentLayoutVersion;
  layout.opacity = 0.85f;
  layout.scale = 1.0f;
  layout.labels = false;
  layout.left_handed = false;

  Control stick;
  stick.id = "lstick";
  stick.label = "Move";
  stick.kind = ControlKind::kLeftStick;
  stick.x = 0.128f;
  stick.y = 0.500f;
  stick.radius = 0.128f;  // Clear above minimap while resting/faint/editing.
  stick.sprite = "stick_base";
  stick.floating = true;
  stick.zone = Zone{0.0f, 0.24f, 0.44f, 0.96f};

  Control pause_btn = MakeBtn("pause", "Pause", kStart, 0.058f, 0.320f, 0.048f, "icon_pause");
  // Minimap tap pauses by default; standalone Pause button can be re-enabled in Customize Layout.
  pause_btn.visible = false;

  layout.controls = {
      stick,
      // Left utility controls (strictly below top HUD; zero duplicate wall/sprint buttons).
      pause_btn,
      MakeBtn("map", "Map", kBack, 0.058f, 0.320f, 0.052f, "icon_map"),
      MakeBtn("allies", "Allies", 0, 0.145f, 0.320f, 0.052f, "icon_allies"),

      // Top-right secondary controls (STRICTLY below Combo Counter / Red-Blue meter @ y >= 0.34).
      MakeBtn("suit", "Switch Suit", kLeftThumb, 0.952f, 0.392f, 0.044f, "icon_suit_red"),
      MakeBtn("sense", "Spider-Sense", 0, 0.794f, 0.398f, 0.048f, "icon_sense",
              ControlKind::kLeftTrigger),

      // Tight curved AAA right-thumb action arc (zero overlap w/ combo y<0.34 & portrait y>0.80).
      MakeBtn("attack", "Attack", kX, 0.808f, 0.568f, 0.078f, "icon_attack"),
      MakeBtn("swing", "Web Swing", 0, 0.930f, 0.556f, 0.074f, "icon_swing",
              ControlKind::kRightTrigger),
      MakeBtn("boost", "Jump / Boost", kA, 0.818f, 0.720f, 0.062f, "icon_jump"),
      MakeBtn("strike", "Web Strike", kY, 0.892f, 0.412f, 0.056f, "icon_strike"),
      MakeBtn("shot", "Web Shot / Grab", kB, 0.706f, 0.652f, 0.058f, "icon_shot"),

      // Contextual controls (climb replaces shield in the exact inner-upper slot during swing/wall).
      MakeBtn("climb", "Climb / Wall Run", kLeftShoulder, 0.716f, 0.490f, 0.054f, "icon_climb"),
      MakeBtn("shield", "Block", kRightShoulder, 0.716f, 0.490f, 0.052f, "icon_shield"),
      MakeBtn("dodge", "Evade", 0, 0.928f, 0.716f, 0.056f, "icon_dodge"),
      MakeBtn("special", "Specials", 0, 0.625f, 0.410f, 0.050f, "icon_special"),
      MakeBtn("talk", "Interact", kY, 0.600f, 0.700f, 0.060f, "icon_talk"),
  };
  return layout;
}

void MirrorLayout(Layout& layout) {
  layout.left_handed = !layout.left_handed;
  for (Control& c : layout.controls) {
    c.x = Clamp(1.0f - c.x, 0.04f, 0.96f);
    if (!c.zone.Empty()) {
      const float nx0 = Clamp(1.0f - c.zone.x1, 0.0f, 1.0f);
      const float nx1 = Clamp(1.0f - c.zone.x0, 0.0f, 1.0f);
      c.zone.x0 = nx0;
      c.zone.x1 = nx1;
    }
  }
  layout.hud_minimap.x = Clamp(1.0f - layout.hud_minimap.x, 0.05f, 0.95f);
  layout.hud_health.x = Clamp(1.0f - layout.hud_health.x, 0.05f, 0.95f);
  layout.hud_boss_bar.x = Clamp(1.0f - layout.hud_boss_bar.x, 0.05f, 0.95f);
  layout.hud_fps.x = Clamp(1.0f - layout.hud_fps.x, 0.05f, 0.95f);
}

float SnapCoord(float value, float step) {
  if (step <= 0.0f) {
    return value;
  }
  return Clamp(std::round(value / step) * step, 0.0f, 1.0f);
}

std::string LayoutToJson(const Layout& layout) {
  json::Object root;
  root.emplace_back("version", static_cast<double>(layout.version));
  root.emplace_back("opacity", static_cast<double>(layout.opacity));
  root.emplace_back("scale", static_cast<double>(layout.scale));
  root.emplace_back("labels", layout.labels);
  root.emplace_back("left_handed", layout.left_handed);
  json::Array controls;
  for (const Control& c : layout.controls) {
    json::Object o;
    o.emplace_back("id", c.id);
    o.emplace_back("label", c.label);
    o.emplace_back("kind", static_cast<double>(static_cast<int>(c.kind)));
    o.emplace_back("button", static_cast<double>(c.button));
    o.emplace_back("x", static_cast<double>(c.x));
    o.emplace_back("y", static_cast<double>(c.y));
    o.emplace_back("r", static_cast<double>(c.radius));
    o.emplace_back("opacity", static_cast<double>(c.opacity));
    o.emplace_back("visible", c.visible);
    if (!c.sprite.empty()) {
      o.emplace_back("sprite", c.sprite);
    }
    if (c.floating) {
      o.emplace_back("floating", true);
    }
    if (!c.zone.Empty()) {
      json::Array zone;
      zone.emplace_back(static_cast<double>(c.zone.x0));
      zone.emplace_back(static_cast<double>(c.zone.y0));
      zone.emplace_back(static_cast<double>(c.zone.x1));
      zone.emplace_back(static_cast<double>(c.zone.y1));
      o.emplace_back("zone", std::move(zone));
    }
    controls.emplace_back(std::move(o));
  }
  root.emplace_back("controls", std::move(controls));
  auto encode_hud = [](const HudWidgetLayout& hw) {
    json::Object o;
    o.emplace_back("x", static_cast<double>(hw.x));
    o.emplace_back("y", static_cast<double>(hw.y));
    o.emplace_back("scale", static_cast<double>(hw.scale));
    return o;
  };
  json::Object hud;
  hud.emplace_back("minimap", encode_hud(layout.hud_minimap));
  hud.emplace_back("health", encode_hud(layout.hud_health));
  hud.emplace_back("boss_bar", encode_hud(layout.hud_boss_bar));
  hud.emplace_back("fps", encode_hud(layout.hud_fps));
  root.emplace_back("hud_widgets", std::move(hud));
  return json::Write(json::Value(std::move(root)));
}

std::optional<Layout> LayoutFromJson(std::string_view text) {
  const json::ParseResult parsed = json::Parse(text);
  if (!parsed.value || !parsed.value->IsObject()) {
    return std::nullopt;
  }
  const json::Value& root = *parsed.value;
  Layout layout = DefaultLayout();
  const json::Value& ver = root["version"];
  const int saved_version = ver.IsNumber() ? static_cast<int>(ver.AsNumber()) : 0;
  if (const json::Value& v = root["opacity"]; v.IsNumber()) {
    layout.opacity = Clamp(static_cast<float>(v.AsNumber()), 0.05f, 1.0f);
  }
  if (const json::Value& v = root["scale"]; v.IsNumber()) {
    layout.scale = Clamp(static_cast<float>(v.AsNumber()), 0.5f, 2.0f);
  }
  if (const json::Value& v = root["labels"]; v.IsBool()) {
    layout.labels = v.AsBool();
  }
  if (const json::Value& v = root["left_handed"]; v.IsBool()) {
    layout.left_handed = v.AsBool();
  }

  // Upgrading from v0..v6 migrates cleanly to the official v7 control set while keeping global
  // opacity, scale, and labels preferences.
  if (saved_version < kCurrentLayoutVersion) {
    if (layout.left_handed) {
      MirrorLayout(layout);
    }
    layout.version = kCurrentLayoutVersion;
    return layout;
  }

  const json::Array& control_items = root["controls"].AsArray();
  for (const json::Value& item : control_items) {
    if (!item.IsObject()) {
      continue;
    }
    const std::string id = item["id"].AsString();
    if (id.empty() || id == "rstick") {
      continue;
    }
    Control* existing = layout.Find(id);
    if (!existing) {
      Control c;
      c.id = id;
      c.label = id;
      layout.controls.push_back(c);
      existing = &layout.controls.back();
    }
    if (const json::Value& v = item["label"]; v.IsString()) {
      existing->label = v.AsString();
    }
    if (const json::Value& v = item["kind"]; v.IsNumber()) {
      const int kind = static_cast<int>(v.AsNumber());
      if (kind >= 0 && kind < static_cast<int>(ControlKind::kCount)) {
        existing->kind = static_cast<ControlKind>(kind);
      }
    }
    if (const json::Value& v = item["button"]; v.IsNumber()) {
      existing->button = static_cast<uint16_t>(Clamp(v.AsNumber(), 0.0, 65535.0));
    }
    existing->x = ClampedUnit(item["x"], existing->x);
    existing->y = ClampedUnit(item["y"], existing->y);
    if (const json::Value& v = item["r"]; v.IsNumber()) {
      existing->radius = Clamp(static_cast<float>(v.AsNumber()), 0.02f, 0.35f);
    }
    if (const json::Value& v = item["opacity"]; v.IsNumber()) {
      existing->opacity = Clamp(static_cast<float>(v.AsNumber()), 0.1f, 1.0f);
    }
    if (const json::Value& v = item["visible"]; v.IsBool()) {
      existing->visible = v.AsBool();
    }
    if (const json::Value& v = item["sprite"]; v.IsString()) {
      existing->sprite = v.AsString();
    }
    if (const json::Value& v = item["floating"]; v.IsBool()) {
      existing->floating = v.AsBool();
    }
    if (const json::Value& v = item["zone"]; v.IsArray() && v.AsArray().size() == 4) {
      const json::Array& zone = v.AsArray();
      if (zone[0].IsNumber() && zone[1].IsNumber() && zone[2].IsNumber() && zone[3].IsNumber()) {
        existing->zone = Zone{ClampedUnit(zone[0], 0.0f), ClampedUnit(zone[1], 0.0f),
                              ClampedUnit(zone[2], 0.0f), ClampedUnit(zone[3], 0.0f)};
      }
    }
  }
  std::erase_if(layout.controls, [](const Control& c) {
    return c.id == "rstick" || c.kind == ControlKind::kRightStick;
  });
  if (const json::Value& hud = root["hud_widgets"]; hud.IsObject()) {
    auto decode_hud = [](const json::Value& v, HudWidgetLayout& dst) {
      if (!v.IsObject()) {
        return;
      }
      if (const json::Value& x = v["x"]; x.IsNumber()) {
        dst.x = Clamp(static_cast<float>(x.AsNumber()), 0.05f, 0.95f);
      }
      if (const json::Value& y = v["y"]; y.IsNumber()) {
        dst.y = Clamp(static_cast<float>(y.AsNumber()), 0.05f, 0.95f);
      }
      if (const json::Value& s = v["scale"]; s.IsNumber()) {
        dst.scale = Clamp(static_cast<float>(s.AsNumber()), 0.60f, 1.50f);
      }
    };
    decode_hud(hud["minimap"], layout.hud_minimap);
    decode_hud(hud["health"], layout.hud_health);
    // The guest HUD node has a fixed native baseline at (0.795, 0.870) scale 1.0. Writing any
    // non-baseline delta to the node can move the health/karma cluster off-screen, so migrate
    // legacy top-left configs AND the short-lived (0.900, 0.920, 0.80) migration back to the
    // exact no-op baseline.
    const bool legacy_top_left = layout.hud_health.x < 0.45f && layout.hud_health.y < 0.35f;
    const bool bad_090_092 = std::fabs(layout.hud_health.x - 0.900f) < 0.002f &&
                             std::fabs(layout.hud_health.y - 0.920f) < 0.002f;
    if (legacy_top_left || bad_090_092) {
      layout.hud_health.x = 0.795f;
      layout.hud_health.y = 0.870f;
      layout.hud_health.scale = 1.00f;
    }
    // Never accept positions beyond the native bottom-right anchor: the cluster cannot move
    // further right/down without clipping out of the frame.
    if (layout.hud_health.x > 0.795f) layout.hud_health.x = 0.795f;
    if (layout.hud_health.y > 0.870f) layout.hud_health.y = 0.870f;
    decode_hud(hud["boss_bar"], layout.hud_boss_bar);
    decode_hud(hud["fps"], layout.hud_fps);
  }
  layout.version = kCurrentLayoutVersion;
  return layout;
}

}  // namespace wos::touch
