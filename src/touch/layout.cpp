#include "touch/layout.h"

#include <algorithm>

#include "touch/json.h"

namespace wos::touch {

namespace {

// Kenney sprite names (third_party/kenney-mobile-controls Style G translucent glass). The overlay
// adds the "_highlight" twin for the pressed state and an action icon for the label; the layout
// JSON may name any other sprite.
constexpr const char* kCircle = "button_circle";
constexpr const char* kPill = "button_circle_wide";
constexpr const char* kBean = "button_bean";
constexpr const char* kHex = "button_hexagon";
constexpr const char* kStickPad = "joystick_circle_pad_d";

Control Button(const char* id, const char* label, uint16_t button, float x, float y, float radius,
               const char* sprite = kCircle) {
  Control c;
  c.id = id;
  c.label = label;
  c.kind = ControlKind::kButton;
  c.button = button;
  c.x = x;
  c.y = y;
  c.radius = radius;
  c.sprite = sprite;
  return c;
}

Control Trigger(const char* id, const char* label, ControlKind kind, float x, float y, float radius) {
  Control c = Button(id, label, 0, x, y, radius, kPill);
  c.kind = kind;
  return c;
}

Control Stick(const char* id, const char* label, ControlKind kind, float x, float y, float radius,
              const char* sprite) {
  Control c;
  c.id = id;
  c.label = label;
  c.kind = kind;
  c.x = x;
  c.y = y;
  c.radius = radius;
  c.sprite = sprite;
  return c;
}

constexpr float kShoulder = 0.040f;  // shoulders & triggers
constexpr float kSystem = 0.032f;    // cam / map / pause pills
constexpr float kStick = 0.100f;     // movement stick
constexpr float kDPad = 0.028f;      // D-pad elements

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

}  // namespace

const Control* Layout::Find(std::string_view id) const {
  const auto it = std::ranges::find(controls, id, &Control::id);
  return it == controls.end() ? nullptr : &*it;
}

Control* Layout::Find(std::string_view id) {
  const auto it = std::ranges::find(controls, id, &Control::id);
  return it == controls.end() ? nullptr : &*it;
}

// Spider-Man: Web of Shadows on Xbox 360, as the game's manual maps it: the left stick moves and
// clicking it switches suits, the right stick is the camera and clicking it re-centres it, A jumps,
// X attacks, Y is the web strike, B is the web shot (red suit) or the grab (black suit), holding RT
// swings and tapping it zips, holding LT is the spider-sense and tapping it locks on, LB is the
// wall sprint and web climb, RB blocks, D-pad down summons an ally and D-pad up dismisses it.
//
// Positions are for a phone held in landscape: the movement stick low on the left, the face
// buttons low on the right with the swing pill above them, the three secondary buttons in a column
// the thumb rocks left to, system buttons along the top edge, the D-pad above the stick.
// AAA Mobile Touch Layout for Spider-Man: Web of Shadows (v3):
// - Left floating virtual stick ONLY (no right joystick; camera look is direct touch-drag anywhere
//   outside buttons and the left stick zone).
// - Lower-right ergonomic thumb arc for Jump (A), Attack (X), Web Shot/Grab (B), Web Strike (Y),
//   and Dodge (RB).
// - Upper-right traversal & suit cluster for Web-Swing/Zip (RT), Wall Sprint (LB), Spider-Sense
//   (LT), and Suit Switch (L3).
// - Compact top-left Ally D-Pad (clear of the minimap and left stick zone) and slim top utility
//   strip (CAM / MAP / PAUSE).
Layout DefaultLayout() {
  Layout layout;
  Control move_stick = Stick("lstick", "L", ControlKind::kLeftStick, 0.145f, 0.580f, kStick, kStickPad);
  // Left thumbstick floats wherever the player lands in the left movement zone (clear of the
  // top-left D-pad and right-side combat/camera area).
  move_stick.floating = true;
  move_stick.zone = Zone{0.0f, 0.32f, 0.40f, 0.90f};

  layout.controls = {
      move_stick,
      Button("l3", "SUIT", kLeftThumb, 0.680f, 0.765f, 0.040f, kHex),
      Button("dpup", "UP", kDPadUp, 0.088f, 0.165f, kDPad, "dpad_element_north"),
      Button("dpdown", "DOWN", kDPadDown, 0.088f, 0.265f, kDPad, "dpad_element_south"),
      Button("dpleft", "LEFT", kDPadLeft, 0.044f, 0.215f, kDPad, "dpad_element_west"),
      Button("dpright", "RIGHT", kDPadRight, 0.132f, 0.215f, kDPad, "dpad_element_east"),
      Trigger("rt", "SWING", ControlKind::kRightTrigger, 0.925f, 0.395f, 0.048f),
      Trigger("lt", "SENSE", ControlKind::kLeftTrigger, 0.715f, 0.415f, 0.040f),
      Button("lb", "SPRINT", kLeftShoulder, 0.820f, 0.390f, kShoulder),
      Button("rb", "DODGE", kRightShoulder, 0.710f, 0.595f, 0.042f),
      Button("y", "STRIKE", kY, 0.840f, 0.545f, 0.048f),
      Button("x", "ATTACK", kX, 0.790f, 0.710f, 0.052f),
      Button("b", "WEB", kB, 0.935f, 0.595f, 0.048f),
      Button("a", "JUMP", kA, 0.910f, 0.775f, 0.052f),
      Button("r3", "CAM", kRightThumb, 0.765f, 0.072f, kSystem, kBean),
      Button("back", "MAP", kBack, 0.848f, 0.072f, kSystem, kBean),
      Button("start", "PAUSE", kStart, 0.930f, 0.072f, kSystem, kBean),
  };
  return layout;
}

std::string LayoutToJson(const Layout& layout) {
  json::Object root;
  root.emplace_back("version", static_cast<double>(layout.version));
  root.emplace_back("opacity", static_cast<double>(layout.opacity));
  root.emplace_back("scale", static_cast<double>(layout.scale));
  root.emplace_back("labels", layout.labels);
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
    layout.scale = Clamp(static_cast<float>(v.AsNumber()), 0.5f, 2.5f);
  }
  layout.labels = root["labels"].IsBool() ? root["labels"].AsBool() : layout.labels;
  const json::Array& control_items = root["controls"].AsArray();
  for (const json::Value& item : control_items) {
    if (!item.IsObject()) {
      continue;
    }
    const std::string id = item["id"].AsString();
    if (id.empty()) {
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
      existing->radius = Clamp(static_cast<float>(v.AsNumber()), 0.01f, 0.5f);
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
  // Strip any legacy right joystick ("rstick" / kRightStick); camera look is direct touch-drag.
  std::erase_if(layout.controls, [](const Control& c) {
    return c.id == "rstick" || c.kind == ControlKind::kRightStick;
  });
  if (saved_version < kCurrentLayoutVersion && control_items.size() >= 14) {
    // Upgrade legacy saved v0/v1/v2 layouts to clean v3 AAA spacing while preserving opacity,
    // scale, and labels.
    Control* dpl = layout.Find("dpleft");
    Control* dpr = layout.Find("dpright");
    if (saved_version < 2 && dpl && dpr && (dpr->x - dpl->x) < 0.065f) {
      const Layout fresh = DefaultLayout();
      for (const char* id : {"lstick", "dpup", "dpdown", "dpleft", "dpright"}) {
        if (const Control* src = fresh.Find(id)) {
          if (Control* dst = layout.Find(id)) {
            *dst = *src;
          }
        }
      }
    }
  }
  layout.version = kCurrentLayoutVersion;
  return layout;
}

}  // namespace wos::touch
