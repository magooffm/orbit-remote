#include "orbit_remote.h"

#include <algorithm>
#include <cstdio>
#include "esphome/components/api/api_server.h"
#include "esphome/components/json/json_util.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include <esp_heap_caps.h>
#include <nvs.h>

namespace esphome {
namespace orbit_remote {

static const char *const TAG = "orbit_remote";
// where the scenes and the child lock are kept in flash (the name from before Orbit Remote, see rooms_store.h)
static const char *const NVS_NS = "homering";

// ---------- colours (as in the mockups) ----------

static const uint32_t BG = 0x0A0F16, WEDGE = 0x121A26, TEXT = 0xEEF4F9, MUTED = 0xA7B2BE, DIM = 0x8A97A6,
                      HUB = 0x0E151F, HUB_EDGE = 0x232B35, TRACK = 0x1B2533, BTN = 0x18222F;
static const uint32_t KIND_COLOUR[] = {0xFFB638, 0x4BC0E0, 0x39D98A, 0xFF7A45, 0xFFB638};
static const uint32_t FLOOR_HUES[] = {0x5B8DEF, 0xA77CF2, 0x2FB8A6, 0xE0A040, 0xD98AC0, 0x8A97A6};

// Material Design Icons: one per kind, then the buttons
static const char *const ICON[] = {"\U000F0335", "\U000F00AC", "\U000F04C3", "\U000F050F", "\U000F1253"};
static const char *const ACTION_ICON[] = {"\U000F0425", "\U000F1255", "\U000F0143", "\U000F04DB",
                                          "\U000F0140", "\U000F04AE", "\U000F040A", "\U000F04AD",
                                          "\U000F099B", "\U000F0193"};
static const char *const I_PAUSE = "\U000F03E4", *const I_POINTER = "\U000F035D";
static const uint8_t NAME_OPACITY = 26;  // of 32
static const int POINTER_Y = -175;       // its middle, from the middle of the screen
static const char *const PADLOCK = "\U000F033E";  // in the small text font
static const char *const PAGE_NAME[] = {"BRIGHTNESS", "WARM / COOL", "COLOUR", "POSITION", "VOLUME",
                                        "TEMPERATURE", "SCENES", "TILT"};

static uint32_t mixc(uint32_t a, uint32_t b, float p) {  // a * p + b * (1 - p)
  uint32_t out = 0;
  for (int s = 16; s >= 0; s -= 8) {
    float v = ((a >> s) & 0xFF) * p + ((b >> s) & 0xFF) * (1 - p);
    out |= (uint32_t) std::lround(std::max(0.0f, std::min(255.0f, v))) << s;
  }
  return out;
}
static uint32_t mixw(uint32_t c, float p) { return mixc(c, WEDGE, p); }
static float lum(uint32_t c) {
  float sum = 0;
  const float w[] = {0.2126f, 0.7152f, 0.0722f};
  for (int i = 0; i < 3; i++) {
    float v = ((c >> (16 - 8 * i)) & 0xFF) / 255.0f;
    v = v <= 0.03928f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
    sum += v * w[i];
  }
  return sum;
}
static uint32_t on_col(uint32_t c) { return lum(c) > 0.179f ? BG : 0xFFFFFF; }
// room temperature against its target: 2° and more colder dark blue, on target neutral, 2° warmer bright red
static uint32_t temp_col(float d) {
  static const float at[] = {-2, -1, 0, 1, 2};
  static const uint32_t col[] = {0x1F4FBF, 0x4F8CF0, 0xD8DEE6, 0xFF8A6B, 0xFF3B30};
  if (std::isnan(d))
    d = 0;
  d = std::max(-2.0f, std::min(2.0f, d));
  for (int i = 0; i < 4; i++)
    if (d <= at[i + 1])
      return mixc(col[i + 1], col[i], (d - at[i]) / (at[i + 1] - at[i]));
  return col[4];
}
static uint32_t hue_col(int h) {
  lv_color_t c = lv_color_hsv_to_rgb(((h % 360) + 360) % 360, 75, 100);
  return lv_color_to_u32(c) & 0xFFFFFF;
}
static uint32_t ct_col(float frac) { return mixc(0xCFE2FF, 0xFF9D4D, frac); }  // warm (0) to cool (1)

static void show(lv_obj_t *o, bool on) {
  if (on)
    lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else
    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}
// LVGL redraws a thing each time it is set, also to what it already is: only pass on real changes
static void set_text(lv_obj_t *label, const char *text) {
  // a label that is cut short does not give its text back as it was set, so a hash of it is kept with the label
  uint32_t h = fnv1_hash(text);
  if (lv_obj_get_user_data(label) == (void *) (uintptr_t) h)
    return;
  lv_obj_set_user_data(label, (void *) (uintptr_t) h);
  lv_label_set_text(label, text);
}
static void set_text_colour(lv_obj_t *o, uint32_t c) {
  if (!lv_color_eq(lv_obj_get_style_text_color(o, LV_PART_MAIN), lv_color_hex(c)))
    lv_obj_set_style_text_color(o, lv_color_hex(c), 0);
}
static void set_bg_colour(lv_obj_t *o, uint32_t c) {
  if (!lv_color_eq(lv_obj_get_style_bg_color(o, LV_PART_MAIN), lv_color_hex(c)))
    lv_obj_set_style_bg_color(o, lv_color_hex(c), 0);
}
static void set_bg_opa(lv_obj_t *o, lv_opa_t opa) {
  if (lv_obj_get_style_bg_opa(o, LV_PART_MAIN) != opa)
    lv_obj_set_style_bg_opa(o, opa, 0);
}
static void set_border(lv_obj_t *o, uint32_t c, int width) {
  if (!lv_color_eq(lv_obj_get_style_border_color(o, LV_PART_MAIN), lv_color_hex(c)))
    lv_obj_set_style_border_color(o, lv_color_hex(c), 0);
  if (lv_obj_get_style_border_width(o, LV_PART_MAIN) != width)
    lv_obj_set_style_border_width(o, width, 0);
}
static void set_font(lv_obj_t *o, const lv_font_t *f) {
  if (lv_obj_get_style_text_font(o, LV_PART_MAIN) != f)
    lv_obj_set_style_text_font(o, f, 0);
}
static void place(lv_obj_t *o, lv_align_t align, int x, int y) {
  if (lv_obj_get_style_align(o, LV_PART_MAIN) != align || lv_obj_get_style_x(o, LV_PART_MAIN) != x ||
      lv_obj_get_style_y(o, LV_PART_MAIN) != y)
    lv_obj_align(o, align, x, y);
}
static float rad(float deg) { return deg * (float) M_PI / 180.0f; }
// angle 0 at 12 o'clock, clockwise; offsets from the screen centre
static int px(float a, float r) { return (int) lroundf(r * sinf(rad(a))); }
static int py(float a, float r) { return (int) lroundf(-r * cosf(rad(a))); }

static lv_obj_t *make_box(lv_obj_t *parent) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(o, LV_OBJ_FLAG_GESTURE_BUBBLE);
  return o;
}
static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t colour) {
  lv_obj_t *l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(colour), 0);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(l, "");
  return l;
}
// an annulus sector, drawn as a wide arc
static lv_obj_t *make_wedge(lv_obj_t *parent) {
  lv_obj_t *a = lv_arc_create(parent);
  lv_obj_remove_style_all(a);
  lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_rounded(a, false, LV_PART_MAIN);
  lv_obj_set_style_arc_opa(a, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_INDICATOR);
  show(a, false);
  return a;
}
static int lv_deg(float a) {  // our angle (0 at 12 o'clock) to LVGL's (0 at 3 o'clock), 0-359
  int d = (int) lroundf(a - 90);
  return ((d % 360) + 360) % 360;
}
static void set_wedge(lv_obj_t *w, float a0, float a1, int r0, int r1, uint32_t colour) {
  lv_obj_set_size(w, 2 * r1, 2 * r1);
  lv_obj_align(w, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_arc_width(w, r1 - r0, LV_PART_MAIN);
  lv_obj_set_style_arc_color(w, lv_color_hex(colour), LV_PART_MAIN);
  if (a1 - a0 >= 359.5f)
    lv_arc_set_bg_angles(w, 0, 360);
  else
    lv_arc_set_bg_angles(w, lv_deg(a0), lv_deg(a1));
  show(w, true);
}
// Memory in the 8 MB PSRAM: the internal RAM is small, and the knob follows hundreds of values
static void *ps_alloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p != nullptr ? p : malloc(n);
}
static float parse_num(const std::string &s, size_t from, size_t *next = nullptr) {
  size_t i = s.find_first_of("-0123456789.", from);
  if (i == std::string::npos)
    return NAN;
  char *end = nullptr;
  float v = strtof(s.c_str() + i, &end);
  if (end == s.c_str() + i)
    return NAN;
  if (next)
    *next = end - s.c_str();
  return v;
}

// ---------- the room list ----------

static Item item_from(JsonObject i, int room) {
  Item it;
  it.entity = i["e"] | "";
  it.name = i["n"] | "?";
  std::string k = i["k"] | "l";
  it.kind = k == "b" ? BLIND : k == "s" ? SPEAKER : k == "h" ? HEAT : LIGHT;
  it.room = room;
  // what it can do (sent with the list, as it does not change)
  if (!i["d"].isNull())
    it.dimmable = (int) (i["d"] | 1) != 0;
  JsonArray t = i["t"].as<JsonArray>();
  if (!t.isNull() && t.size() == 2) {
    it.has_ct = true;
    it.ct_min = t[0] | 2000;
    it.ct_max = t[1] | 6500;
  }
  it.has_colour = (int) (i["c"] | 0) != 0;
  it.has_tilt = (int) (i["a"] | 0) != 0;
  JsonArray r = i["r"].as<JsonArray>();
  if (!r.isNull() && r.size() == 2) {
    it.tmin = r[0] | 5.0f;
    it.tmax = r[1] | 30.0f;
  }
  return it;
}

// carry a thing's last known state over to the new list
static void keep_state(Item &to, const Item &from) {
  to.known = from.known;
  to.available = from.available;
  to.on = from.on;
  to.bri = from.bri;
  to.ct = from.ct;
  to.hue = from.hue;
  to.sat = from.sat;
  to.pos = from.pos;
  to.has_pos = from.has_pos;
  to.tilt = from.tilt;
  to.vol = from.vol;
  to.title = from.title;
  to.cur = from.cur;
  to.target = from.target;
  to.valve = from.valve;
  to.hold_until = from.hold_until;
}

bool OrbitRemote::set_rooms(const std::string &text) {
  if (text.rfind("v1|", 0) != 0) {
    ESP_LOGW(TAG, "Unknown room list format (%u bytes): update the Home Assistant script", (unsigned) text.size());
    return false;
  }
  if (text == this->last_text_)
    return true;  // the same as before (from flash at boot, then again from Home Assistant): keep the place
  JsonDocument doc = json::parse_json(text.substr(3));
  JsonArray floors = doc["f"].as<JsonArray>();
  if (floors.isNull()) {
    ESP_LOGW(TAG, "The room list is not valid JSON (%u bytes)", (unsigned) text.size());
    return false;
  }
  std::vector<Floor> nf;
  std::vector<Room> nr;
  std::vector<Item> ni;
  std::vector<std::pair<int, JsonArray>> groups;  // group item, its members (added after all room items)
  for (JsonObject f : floors) {
    nf.push_back({f["n"] | "?", FLOOR_HUES[nf.size() % 6]});
    for (JsonObject r : f["r"].as<JsonArray>()) {
      Room room;
      room.name = r["n"] | "?";
      room.floor = nf.size() - 1;
      for (JsonObject i : r["i"].as<JsonArray>()) {
        Item it = item_from(i, nr.size());
        if (it.kind == HEAT && room.heat < 0)
          room.heat = ni.size();
        JsonArray m = i["m"].as<JsonArray>();
        if (!m.isNull() && m.size() > 0)
          groups.push_back({(int) ni.size(), m});
        room.items.push_back(ni.size());
        ni.push_back(it);
      }
      nr.push_back(room);
    }
  }
  int in_rooms = ni.size();
  for (auto &g : groups) {
    for (JsonObject m : g.second) {
      Item it = item_from(m, ni[g.first].room);
      it.kind = LIGHT;
      ni[g.first].members.push_back(ni.size());
      ni.push_back(it);
    }
  }
  // keep what is known about each thing from before
  for (Item &it : ni) {
    auto old = this->by_entity_.find(it.entity);
    if (old == this->by_entity_.end())
      continue;
    keep_state(it, this->items_[old->second[0]]);
  }

  // the outside temperature sensor for the home screen, if the script names one
  std::string outside = doc["o"] | "";
  bool late_outside = false;
  if (!outside.empty() && outside != this->outside_entity_) {
    this->outside_entity_ = outside;
    char *entity = (char *) ps_alloc(outside.size() + 1);
    memcpy(entity, outside.c_str(), outside.size() + 1);
    this->outside_cstr_ = entity;
    api::global_api_server->subscribe_home_assistant_state(entity, nullptr, [this](StringRef v) {
      std::string s = v.str();
      this->outside_ = parse_num(s, 0);
      this->dirty_ = true;
    });
    late_outside = true;
  }
  this->floors_ = std::move(nf);
  this->rooms_ = std::move(nr);
  this->items_ = std::move(ni);
  this->room_items_ = in_rooms;
  this->by_entity_.clear();
  for (size_t i = 0; i < this->items_.size(); i++)
    this->by_entity_[this->items_[i].entity].push_back(i);

  bool late = late_outside;
  for (size_t i = 0; i < this->items_.size(); i++)
    late |= this->subscribe_(i);
  char buf[80];
  snprintf(buf, sizeof(buf), "%u floors, %u rooms, %d things", (unsigned) this->floors_.size(),
           (unsigned) this->rooms_.size(), in_rooms);
  this->summary_ = buf;
  ESP_LOGI(TAG, "Room list: %s, %u lights in groups, following %u values, %u kB internal RAM free",
           buf, (unsigned) (this->items_.size() - in_rooms), (unsigned) this->sub_count_,
           (unsigned) (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

  // Home Assistant takes the list of things to follow when it connects: things added later only get their
  // states after a restart
  if (late && api::global_api_server != nullptr && api::global_api_server->is_connected()) {
    ESP_LOGW(TAG, "New things in the room list: restarting so Home Assistant sends their states");
    this->set_timeout("restart", 2000, []() { App.safe_reboot(); });
  }

  this->last_text_ = text;
  this->pending_ = false;
  this->cancel_timeout("send");
  this->screen_ = HOME;
  this->group_ = -1;
  this->sel_ = 0;
  this->dirty_ = true;
  return true;
}

enum Field : uint8_t { F_STATE, F_BRI, F_CT, F_HS, F_POS, F_VOL, F_TITLE, F_CUR, F_TARGET, F_VALVE, F_MODE, F_TILT };

// what a subscription's callback needs, one pointer, so the callback is stored without a heap copy
struct SubCtx {
  OrbitRemote *ring;
  uint16_t sid;
  uint8_t field;
};

bool OrbitRemote::subscribe_(int item) {
  const Item &it = this->items_[item];
  std::vector<std::pair<const char *, Field>> subs = {{nullptr, F_STATE}};
  switch (it.kind) {
    case LIGHT:
      subs.push_back({"brightness", F_BRI});
      if (it.has_ct)
        subs.push_back({"color_temp_kelvin", F_CT});
      if (it.has_colour)
        subs.push_back({"hs_color", F_HS});
      if (it.has_ct && it.has_colour)
        subs.push_back({"color_mode", F_MODE});  // which of the two to keep in a scene
      break;
    case BLIND:
      subs.push_back({"current_position", F_POS});
      if (it.has_tilt)
        subs.push_back({"current_tilt_position", F_TILT});
      break;
    case SPEAKER:
      subs.insert(subs.end(), {{"volume_level", F_VOL}, {"media_title", F_TITLE}});
      break;
    case HEAT:
      subs.insert(subs.end(), {{"current_temperature", F_CUR}, {"temperature", F_TARGET}, {"command_value", F_VALVE}});
      break;
    default:
      break;
  }
  // only what is not followed yet (a light can gain warm / cool with a new list)
  std::vector<std::pair<const char *, Field>> todo;
  for (auto &s : subs)
    if (this->subscribed_.insert(it.entity + "#" + std::to_string(s.second)).second)
      todo.push_back(s);
  if (todo.empty())
    return false;
  // the entity id must live as long as the API server: kept in PSRAM, never freed (a restart clears it)
  char *entity = (char *) ps_alloc(it.entity.size() + 1);
  memcpy(entity, it.entity.c_str(), it.entity.size() + 1);
  uint16_t sid = this->sub_entities_.size();
  this->sub_entities_.push_back(entity);
  for (auto &s : todo) {
    auto *ctx = new (ps_alloc(sizeof(SubCtx))) SubCtx{this, sid, (uint8_t) s.second};
    api::global_api_server->subscribe_home_assistant_state(
        entity, s.first, [ctx](StringRef v) { ctx->ring->on_sub_(ctx->sid, ctx->field, v); });
    this->sub_count_++;
  }
  return true;
}

void OrbitRemote::on_sub_(uint16_t sid, uint8_t field, StringRef value) {
  auto f = this->by_entity_.find(this->sub_entities_[sid]);
  if (f == this->by_entity_.end())
    return;
  for (int i : f->second)
    this->on_state_(i, field, value);
}

void OrbitRemote::on_state_(int index, uint8_t field, StringRef value) {
  Item &it = this->items_[index];
  if (millis() < it.hold_until)
    return;  // the knob owns the value while it is used: a fading group reports old steps for a while
  std::string s = value.str();
  float num = parse_num(s, 0);
  bool is_num = !std::isnan(num) && s != "None";
  switch (field) {
    case F_STATE:
      it.known = true;
      it.available = s != "unavailable" && s != "unknown";
      if (it.kind == LIGHT)
        it.on = s == "on";
      else if (it.kind == BLIND) {
        it.on = s == "open" || s == "opening";
        if (!it.has_pos)
          it.pos = it.on ? 100 : 0;
      } else if (it.kind == SPEAKER)
        it.on = s == "playing";
      else if (it.kind == HEAT)
        it.on = s != "off" && it.available;
      break;
    case F_BRI:
      if (is_num)
        it.bri = std::max(1, (int) lroundf(num / 2.55f));
      break;
    case F_CT:
      if (is_num)
        it.ct = (int) lroundf(num);
      break;
    case F_HS: {
      size_t next = 0;
      float h = parse_num(s, 0, &next);
      if (!std::isnan(h)) {
        it.hue = (int) lroundf(h);
        float sat = parse_num(s, next);
        if (!std::isnan(sat))
          it.sat = (int) lroundf(sat);
      }
      break;
    }
    case F_POS:
      if (is_num) {
        it.pos = (int) lroundf(num);
        it.has_pos = true;
      }
      break;
    case F_VOL:
      if (is_num)
        it.vol = (int) lroundf(num * 100);
      break;
    case F_TITLE:
      it.title = (s == "None" || s == "unknown") ? "" : s;
      break;
    case F_CUR:
      it.cur = is_num ? num : NAN;
      break;
    case F_TARGET:
      it.target = is_num ? num : NAN;
      break;
    case F_VALVE:
      it.valve = is_num ? (int) lroundf(num) : -1;
      break;
    case F_TILT:
      if (is_num)
        it.tilt = (int) lroundf(num);
      break;
    case F_MODE:
      if (s == "None" || s == "unknown")
        break;
      it.hs_mode = s == "hs" || s == "xy" || s.rfind("rgb", 0) == 0;
      it.mode_known = true;
      break;
  }
  this->dirty_ = true;
}

// ---------- the model ----------

int OrbitRemote::slot_count_() const {
  if (this->screen_ == PIN)
    return 10;
  if (this->screen_ == HOME)
    return this->rooms_.size();
  if (this->group_ >= 0)
    return this->items_[this->group_].members.size();
  if (this->room_ >= (int) this->rooms_.size())
    return 0;
  return this->rooms_[this->room_].items.size();
}
int OrbitRemote::slot_item_(int slot) const {
  if (this->group_ >= 0)
    return this->items_[this->group_].members[slot];
  // (no "All lights" slice: groups, chosen with the label, do that job)
  return this->rooms_[this->room_].items[slot];
}
Kind OrbitRemote::slot_kind_(int slot) const {
  int i = this->slot_item_(slot);
  return i < 0 ? ALL_LIGHTS : this->items_[i].kind;
}
int OrbitRemote::lights_in_(int room) const {
  int n = 0;
  for (int i : this->rooms_[room].items)
    n += this->items_[i].kind == LIGHT;
  return n;
}
int OrbitRemote::lights_on_(int room) const {
  int n = 0;
  for (int i : this->rooms_[room].items)
    n += this->items_[i].kind == LIGHT && this->items_[i].on;
  return n;
}
int OrbitRemote::members_on_(int group) const {
  int n = 0;
  for (int i : this->items_[group].members)
    n += this->items_[i].on;
  return n;
}
bool OrbitRemote::room_has_(int room, Kind kind) const {
  for (int i : this->rooms_[room].items) {
    const Item &it = this->items_[i];
    if (it.kind != kind)
      continue;
    if (kind == SPEAKER && it.on)
      return true;  // playing
    // heating: the valve is open, or (without a valve reading) the room is below its target
    if (kind == HEAT && it.on &&
        (it.valve > 0 || (it.valve < 0 && !std::isnan(it.cur) && !std::isnan(it.target) && it.cur < it.target)))
      return true;
  }
  return false;
}
int OrbitRemote::total_lights_on_() const {
  int n = 0;
  for (size_t r = 0; r < this->rooms_.size(); r++)
    n += this->lights_on_(r);
  return n;
}
bool OrbitRemote::slot_active_(int slot) const {
  int i = this->slot_item_(slot);
  if (i < 0)
    return this->lights_on_(this->room_) > 0;
  const Item &it = this->items_[i];
  if (it.kind == BLIND)
    return it.pos > 0;
  if (it.kind == HEAT)
    return it.valve > 0;
  return it.on;
}
std::string OrbitRemote::slot_name_(int slot) const {
  int i = this->slot_item_(slot);
  return i < 0 ? std::string("All lights") : this->items_[i].name;
}
std::string OrbitRemote::slot_sub_(int slot) const {
  char b[64];
  int i = this->slot_item_(slot);
  if (i < 0) {
    snprintf(b, sizeof(b), "%d of %d on", this->lights_on_(this->room_), this->lights_in_(this->room_));
    return b;
  }
  const Item &it = this->items_[i];
  if (!it.known)
    return "";
  if (!it.available)
    return "Unavailable";
  switch (it.kind) {
    case LIGHT:
      if (!it.on)
        return "Off";
      if (!it.dimmable)
        return "On";
      snprintf(b, sizeof(b), "%d %%", it.bri);
      return b;
    case BLIND:
      if (it.pos <= 0)
        return "Closed";
      if (it.pos >= 100)
        return "Open";
      snprintf(b, sizeof(b), "%d %% open", it.pos);
      return b;
    case SPEAKER:
      if (!it.on)
        return "Paused";
      snprintf(b, sizeof(b), "Playing · %d %%", it.vol);
      return b;
    case HEAT:
      if (!it.on)
        return "Off";
      if (std::isnan(it.cur) || std::isnan(it.target))
        return "";
      snprintf(b, sizeof(b), "%.1f° → %.1f°", it.cur, it.target);
      return b;
    default:
      return "";
  }
}
std::string OrbitRemote::room_sub_(int room) const {
  std::string out;
  char b[32];
  const Room &r = this->rooms_[room];
  if (r.heat >= 0 && !std::isnan(this->items_[r.heat].cur)) {
    snprintf(b, sizeof(b), "%.1f°", this->items_[r.heat].cur);
    out = b;
  }
  int n = this->lights_on_(room);
  if (n) {
    snprintf(b, sizeof(b), "%d %s", n, n == 1 ? "light" : "lights");
    out += (out.empty() ? "" : " · ") + std::string(b);
  }
  if (this->room_has_(room, SPEAKER))
    out += (out.empty() ? "" : " · ") + std::string("music");
  return out.empty() ? "All off" : out;
}

// ---------- adjusting ----------

std::vector<Page> OrbitRemote::pages_() const {
  int i = this->slot_item_(this->slot_);
  if (i < 0)
    return {P_BRI};
  const Item &it = this->items_[i];
  switch (it.kind) {
    case LIGHT: {
      std::vector<Page> p;
      if (it.dimmable || it.has_ct || it.has_colour || !it.members.empty())
        p.push_back(P_SCENE);  // left of brightness: one swipe right
      p.push_back(P_BRI);
      if (it.has_ct)
        p.push_back(P_CT);
      if (it.has_colour)
        p.push_back(P_HUE);
      return p;
    }
    case BLIND:
      if (it.has_tilt)
        return {P_SCENE, P_POS, P_TILT};
      return {P_SCENE, P_POS};
    case SPEAKER:
      return {P_VOL};
    case HEAT:
      return {P_TEMP};
    default:
      return {P_BRI};
  }
}
int OrbitRemote::first_page_() const {
  auto p = this->pages_();
  for (size_t k = 0; k < p.size(); k++)
    if (p[k] == P_BRI || p[k] == P_POS)
      return k;
  return 0;
}
Page OrbitRemote::page_kind_() const {
  auto p = this->pages_();
  return p[std::min<int>(this->page_, p.size() - 1)];
}

float OrbitRemote::current_value_() const {
  int i = this->slot_item_(this->slot_);
  if (i < 0) {
    int n = 0, sum = 0;
    for (int j : this->rooms_[this->room_].items) {
      const Item &l = this->items_[j];
      if (l.kind == LIGHT && l.on) {
        n++;
        sum += l.dimmable ? l.bri : 100;
      }
    }
    return n ? (float) lroundf((float) sum / n) : 0;
  }
  const Item &it = this->items_[i];
  switch (this->page_kind_()) {
    case P_BRI:
      return it.on ? it.bri : 0;
    case P_CT:
      return it.ct;
    case P_HUE:
      return it.hue;
    case P_POS:
      return it.pos;
    case P_VOL:
      return it.vol;
    case P_TEMP:
      return std::isnan(it.target) ? 20.0f : it.target;
    case P_SCENE:
      return this->scene_sel_;
    case P_TILT:
      return it.tilt;
  }
  return 0;
}
float OrbitRemote::vmin_() const {
  int i = this->slot_item_(this->slot_);
  switch (this->page_kind_()) {
    case P_TEMP:
      return this->items_[i].tmin;
    case P_CT:
      return this->items_[i].ct_min;
    default:
      return 0;
  }
}
float OrbitRemote::vmax_() const {
  int i = this->slot_item_(this->slot_);
  switch (this->page_kind_()) {
    case P_TEMP:
      return this->items_[i].tmax;
    case P_CT:
      return this->items_[i].ct_max;
    case P_HUE:
      return 360;
    default:
      return 100;
  }
}

void OrbitRemote::hold_(uint32_t ms) {
  uint32_t until = millis() + ms;
  int i = this->slot_item_(this->slot_);
  if (i >= 0) {
    this->items_[i].hold_until = until;
    return;
  }
  for (int j : this->rooms_[this->room_].items)
    if (this->items_[j].kind == LIGHT)
      this->items_[j].hold_until = until;
}

void OrbitRemote::set_value_(float v) {
  this->adj_ = v;
  int i = this->slot_item_(this->slot_);
  Page page = this->page_kind_();
  // show it at once; Home Assistant's own reports are ignored while the knob is in use
  if (i < 0) {
    for (int j : this->rooms_[this->room_].items) {
      Item &l = this->items_[j];
      if (l.kind != LIGHT)
        continue;
      l.on = v > 0;
      if (v > 0 && l.dimmable)
        l.bri = (int) v;
    }
  } else {
    Item &it = this->items_[i];
    switch (page) {
      case P_BRI:
        it.on = v > 0;
        if (v > 0)
          it.bri = (int) v;
        break;
      case P_CT:
        it.ct = (int) v;
        it.hs_mode = false;
        it.on = true;
        break;
      case P_HUE:
        it.hue = (int) v;
        it.hs_mode = true;
        it.on = true;
        break;
      case P_POS:
        it.pos = (int) v;
        break;
      case P_VOL:
        it.vol = (int) v;
        break;
      case P_TEMP:
        it.target = v;
        break;
      case P_TILT:
        it.tilt = (int) v;
        break;
      case P_SCENE:
        break;
    }
  }
  this->hold_(4000);
  this->pending_ = true;
  this->pend_room_ = this->room_;
  this->pend_item_ = i;
  this->pend_kind_ = this->slot_kind_(this->slot_);
  this->pend_page_ = page;
  this->pend_val_ = v;
  // sent once, after the knob has rested: each step restarts the wait, so no half-way values are sent
  // (a stream of commands queues up in a Zigbee group and plays out for seconds)
  uint32_t wait = this->send_delay_number_ ? (uint32_t) this->send_delay_number_->state : 500;
  this->set_timeout("send", wait, [this]() { this->send_(); });
  this->dirty_ = true;
}

std::string OrbitRemote::room_light_ids_(int room) const {
  std::string ids;
  for (int j : this->rooms_[room].items)
    if (this->items_[j].kind == LIGHT)
      ids += (ids.empty() ? "" : ", ") + this->items_[j].entity;
  return ids;
}

void OrbitRemote::call_(const std::string &action, const std::string &entity, const char *key,
                     const std::string &value, bool is_template) {
  ESP_LOGD(TAG, "%s %s %s %s", action.c_str(), entity.c_str(), key ? key : "", value.c_str());
  std::string k = key ? key : "";
  api::HomeassistantActionRequest req;
  req.service = ProgmemStringRef(StringRef(action));
  req.data.init(1 + (key && !is_template ? 1 : 0));
  auto &e = req.data.emplace_back();
  e.key = ProgmemStringRef::from_lit("entity_id");
  e.value = ProgmemStringRef(StringRef(entity));
  if (key && !is_template) {
    auto &kv = req.data.emplace_back();
    kv.key = ProgmemStringRef(StringRef(k));
    kv.value = ProgmemStringRef(StringRef(value));
  }
  // a template is rendered by Home Assistant, so a list like [30, 100] arrives as a list, not as text
  if (key && is_template) {
    req.data_template.init(1);
    auto &kv = req.data_template.emplace_back();
    kv.key = ProgmemStringRef(StringRef(k));
    kv.value = ProgmemStringRef(StringRef(value));
  }
  api::global_api_server->send_homeassistant_action(req);
}

void OrbitRemote::send_() {
  if (!this->pending_)
    return;
  this->pending_ = false;
  if (this->pend_room_ >= (int) this->rooms_.size())
    return;
  char b[32];
  float v = this->pend_val_;
  std::string entity = this->pend_item_ < 0 ? this->room_light_ids_(this->pend_room_)
                                            : this->items_[this->pend_item_].entity;
  switch (this->pend_page_) {
    case P_BRI:
      if (v <= 0)
        this->call_("light.turn_off", entity);
      else
        this->call_("light.turn_on", entity, "brightness_pct", std::to_string((int) v));
      break;
    case P_CT:
      this->call_("light.turn_on", entity, "color_temp_kelvin", std::to_string((int) v));
      break;
    case P_HUE:
      snprintf(b, sizeof(b), "{{ [%d, %d] }}", (int) v, this->items_[this->pend_item_].sat > 0 ?
                                                          this->items_[this->pend_item_].sat : 100);
      this->call_("light.turn_on", entity, "hs_color", b, true);
      break;
    case P_POS:
      this->call_("cover.set_cover_position", entity, "position", std::to_string((int) v));
      break;
    case P_VOL:
      snprintf(b, sizeof(b), "%.2f", v / 100.0f);
      this->call_("media_player.volume_set", entity, "volume_level", b);
      break;
    case P_TEMP:
      snprintf(b, sizeof(b), "%.1f", v);
      this->call_("climate.set_temperature", entity, "temperature", b);
      break;
    case P_TILT:
      this->call_("cover.set_cover_tilt_position", entity, "tilt_position", std::to_string((int) v));
      break;
    case P_SCENE:
      break;
  }
  this->note_switch_(this->pend_kind_);
  // Home Assistant's reports lag behind; keep showing what was sent for a moment
  uint32_t until = millis() + 4000;
  if (this->pend_item_ >= 0)
    this->items_[this->pend_item_].hold_until = until;
  else
    for (int j : this->rooms_[this->pend_room_].items)
      if (this->items_[j].kind == LIGHT)
        this->items_[j].hold_until = until;
  this->dirty_ = true;
}

void OrbitRemote::button_(Action action) {
  int i = this->slot_item_(this->slot_);
  Kind kind = this->slot_kind_(this->slot_);
  // a group's lights are only a way in; stopping a blind and saving a scene switch nothing, so they never wait
  if (action != A_MEMBERS && !this->allowed_(kind, action != A_STOP && action != A_SAVE))
    return;
  this->feedback_kind_(2);
  if (action == A_POWER || action == A_UP || action == A_DOWN)
    this->note_switch_(kind);
  switch (action) {
    case A_POWER:
      if (i < 0) {
        bool any = this->lights_on_(this->room_) > 0;
        this->call_(any ? "light.turn_off" : "light.turn_on", this->room_light_ids_(this->room_));
        for (int j : this->rooms_[this->room_].items)
          if (this->items_[j].kind == LIGHT)
            this->items_[j].on = !any;
      } else {
        this->call_("light.toggle", this->items_[i].entity);
        this->items_[i].on = !this->items_[i].on;
      }
      this->hold_(4000);
      this->page_ = this->first_page_();
      this->adj_ = this->current_value_();
      break;
    case A_MEMBERS:
      // the group's own lights, as a ring like a room's; with only one light, straight to it
      this->group_ = i;
      this->group_slot_ = this->slot_;
      this->sel_ = 0;
      if (this->items_[i].members.size() == 1) {
        this->slot_ = 0;
        this->page_ = this->first_page_();
        this->screen_ = ADJUST;
        this->adj_ = this->current_value_();
      } else {
        this->screen_ = ROOM;
      }
      break;
    case A_UP:
    case A_STOP:
    case A_DOWN: {
      static const char *const act[] = {"cover.open_cover", "cover.stop_cover", "cover.close_cover"};
      this->call_(act[action - A_UP], this->items_[i].entity);
      break;
    }
    case A_RESTORE:
      this->load_scenes_(i);
      if (this->scenes_[this->scene_sel_].set) {
        this->restore_scene_(i, this->scene_sel_);
        this->note_switch_(kind);
      } else {
        this->feedback_kind_(1);
      }
      break;
    case A_SAVE:
      this->load_scenes_(i);
      if (this->scenes_[this->scene_sel_].set &&
          !(this->confirm_slot_ == this->scene_sel_ && millis() < this->confirm_until_)) {
        // replacing a saved scene takes a second tap
        this->confirm_slot_ = this->scene_sel_;
        this->confirm_until_ = millis() + 3000;
        this->set_timeout("confirm", 3100, [this]() { this->dirty_ = true; });
        break;
      }
      this->confirm_slot_ = -1;
      this->save_scene_(i, this->scene_sel_);
      this->feedback_kind_(1);
      break;
    case A_PREV:
    case A_PLAY:
    case A_NEXT: {
      static const char *const act[] = {"media_player.media_previous_track", "media_player.media_play_pause",
                                        "media_player.media_next_track"};
      this->call_(act[action - A_PREV], this->items_[i].entity);
      if (action == A_PLAY) {
        this->items_[i].on = !this->items_[i].on;
        this->hold_(2000);
      }
      break;
    }
  }
  this->dirty_ = true;
}

void OrbitRemote::swipe_(int dir) {
  auto pages = this->pages_();
  int np = std::max(0, std::min((int) pages.size() - 1, this->page_ + dir));
  this->last_swipe_ = millis();
  if (np == this->page_) {
    this->feedback_kind_(1);
    return;
  }
  this->page_ = np;
  this->adj_ = this->current_value_();
  this->feedback_kind_(2);
  this->dirty_ = true;
}

// ---------- the knob and taps ----------

void OrbitRemote::feedback_kind_(int kind) {
  // a click of the knob was felt when it happened; only a different outcome (the end was reached) is still news
  if (this->turning_felt_ && (kind == 0 || kind == this->felt_kind_.load(std::memory_order_relaxed)))
    return;
  this->last_used_ = millis();
  int8_t k = kind;
  if (this->feedback_queue_ != nullptr)
    xQueueSend(this->feedback_queue_, &k, 0);
}

void OrbitRemote::feedback_task_(void *arg) {
  auto *self = static_cast<OrbitRemote *>(arg);
  int8_t kind;
  while (true) {
    if (xQueueReceive(self->feedback_queue_, &kind, portMAX_DELAY) == pdTRUE)
      self->feedback_.call(kind);
  }
}

void OrbitRemote::on_step_(void *arg, int dir) {
  auto *self = static_cast<OrbitRemote *>(arg);
  int8_t kind = self->expected_[dir > 0 ? 0 : 1].load(std::memory_order_relaxed);
  self->felt_kind_.store(kind, std::memory_order_relaxed);
  if (kind >= 0)
    xQueueSend(self->feedback_queue_, &kind, 0);
}

void OrbitRemote::expect_() {
  int8_t kind[2] = {0, 0};
  if (this->rooms_.empty()) {
    kind[0] = kind[1] = -1;
  } else if (this->screen_ != ADJUST) {
    if (this->slot_count_() == 0)
      kind[0] = kind[1] = -1;
  } else {
    Page page = this->page_kind_();
    Kind k = this->slot_kind_(this->slot_);
    if (page != P_SCENE && (this->locked_(k) || this->cooling_(k))) {
      kind[0] = kind[1] = 1;
    } else if (page == P_SCENE) {
      kind[0] = this->scene_sel_ >= SCENES - 1;
      kind[1] = this->scene_sel_ <= 0;
    } else if (page != P_HUE) {
      // the slowest step; if a fast one gets to the end, turn_() still says so
      float pct = this->step_number_ ? std::max(1.0f, this->step_number_->state) : 2.0f;
      float step = page == P_TEMP ? 0.5f : page == P_CT ? 50.0f : pct;
      kind[0] = this->adj_ + step >= this->vmax_();
      kind[1] = this->adj_ - step <= this->vmin_();
    }
  }
  this->expected_[0].store(kind[0], std::memory_order_relaxed);
  this->expected_[1].store(kind[1], std::memory_order_relaxed);
}

void OrbitRemote::turn(int steps, bool felt) {
  this->last_used_ = millis();
  this->turning_felt_ = felt && this->knob_ != nullptr;
  this->turn_(steps);
  this->turning_felt_ = false;
  this->expect_();
}

void OrbitRemote::turn_(int steps) {
  if (steps == 0 || this->rooms_.empty())
    return;
  if (this->screen_ == ADJUST && this->page_kind_() != P_SCENE && !this->allowed_(this->slot_kind_(this->slot_)))
    return;
  uint32_t now = millis(), dt = now - this->last_turn_;
  this->last_turn_ = now;
  float sps = dt > 400 ? 0.0f : std::abs(steps) * 1000.0f / std::max<uint32_t>(dt, 10);
  this->turn_speed_ = dt > 400 ? sps : 0.5f * this->turn_speed_ + 0.5f * sps;  // steps per second, smoothed
  float v = this->turn_speed_;

  if (this->screen_ != ADJUST) {
    int n = this->slot_count_();
    if (n == 0)
      return;
    this->sel_ = ((this->sel_ + steps) % n + n) % n;
    // the ring glides to its new place in the direction of the turn: drawn shifted back by the steps
    // taken, and the shift eases away (a jump of half the ring, with 2 slices, looks the same either way)
    if (n > 1) {
      float sel_w = n <= 5 ? 360.0f / n : 64, other = (360 - sel_w) / (n - 1);
      // turning adds to how far the ring still has to go: a quick spin builds up and runs on longer
      this->anim_off_ = std::max(-360.0f, std::min(360.0f, this->anim_off_ + steps * other));
    }
    this->feedback_kind_(0);
    this->dirty_ = true;
    return;
  }
  // the faster the knob turns, the more each step moves, up to 4 times as much
  int mult = v > 25 ? 4 : v > 14 ? 3 : v > 7 ? 2 : 1;
  Page page = this->page_kind_();
  if (page == P_SCENE) {
    int ns = std::max(0, std::min(SCENES - 1, this->scene_sel_ + steps));
    if (ns == this->scene_sel_) {
      this->feedback_kind_(1);
      return;
    }
    this->scene_sel_ = ns;
    this->confirm_slot_ = -1;
    this->feedback_kind_(0);
    this->dirty_ = true;
    return;
  }
  float pct = this->step_number_ ? std::max(1.0f, this->step_number_->state) : 2.0f;
  float step = page == P_TEMP ? 0.5f * (mult > 1 ? 2 : 1) : page == P_CT ? 50.0f * mult
               : page == P_HUE                                           ? 3.0f * mult
                                                                         : pct * mult;
  float lo = this->vmin_(), hi = this->vmax_();
  float nv = this->adj_ + steps * step;
  if (page == P_HUE) {
    nv = fmodf(fmodf(nv, 360) + 360, 360);  // colour goes round
  } else {
    nv = std::max(lo, std::min(hi, nv));
    if (page == P_TEMP)
      nv = roundf(nv * 2) / 2;
  }
  if (nv == this->adj_) {
    this->feedback_kind_(1);  // already at the end
    return;
  }
  this->set_value_(nv);
  this->feedback_kind_(page != P_HUE && (nv <= lo || nv >= hi) ? 1 : 0);
}

void OrbitRemote::open_slot_(int slot) {
  if (this->screen_ == PIN) {
    this->sel_ = slot;
    this->pin_digit_(slot);
    return;
  }
  if (this->screen_ == HOME) {
    this->room_ = slot;
    this->screen_ = ROOM;
    this->group_ = -1;
    this->sel_ = 0;
    if (this->rooms_[slot].items.size() == 1) {
      // a room with one thing: straight to it
      this->slot_ = 0;
      this->page_ = this->first_page_();
      this->screen_ = ADJUST;
      this->adj_ = this->current_value_();
    }
  } else {
    this->sel_ = slot;
    int i = this->slot_item_(slot);
    if (i >= 0 && this->items_[i].kind == LIGHT && !this->items_[i].dimmable && this->items_[i].members.empty()) {
      // a light that only switches: a tap switches it
      if (!this->allowed_(LIGHT))
        return;
      this->note_switch_(LIGHT);
      Item &it = this->items_[i];
      this->call_("light.toggle", it.entity);
      it.on = !it.on;
      it.hold_until = millis() + 4000;
    } else {
      this->slot_ = slot;
      this->page_ = this->first_page_();
      this->screen_ = ADJUST;
      this->adj_ = this->current_value_();
    }
  }
  this->feedback_kind_(2);
  this->dirty_ = true;
}

void OrbitRemote::back_() {
  if (millis() - this->last_swipe_ < 400)
    return;  // the end of a swipe, not a tap
  if (this->screen_ == PIN) {
    this->close_pin_();
    this->feedback_kind_(2);
    return;
  }
  bool lone = this->group_ >= 0 && this->items_[this->group_].members.size() == 1;
  bool lone_room = this->group_ < 0 && this->rooms_[this->room_].items.size() == 1;
  if (this->screen_ == ADJUST && lone_room) {
    this->screen_ = HOME;
    this->sel_ = this->room_;
  } else if (this->screen_ == ADJUST && !lone) {
    this->screen_ = ROOM;
    this->sel_ = this->slot_;
  } else if ((this->screen_ == ROOM || this->screen_ == ADJUST) && this->group_ >= 0) {
    // from a group's lights back to the group
    this->group_ = -1;
    this->slot_ = this->group_slot_;
    this->sel_ = this->group_slot_;
    this->page_ = this->first_page_();
    this->screen_ = ADJUST;
    this->adj_ = this->current_value_();
  } else if (this->screen_ == ROOM) {
    this->screen_ = HOME;
    this->sel_ = this->room_;
  }
  this->feedback_kind_(2);
  this->dirty_ = true;
}

// ---------- child lock and cooldown ----------

static bool still(uint32_t until) { return until != 0 && (int32_t) (until - millis()) > 0; }
static int seconds_left(uint32_t until) { return ((int32_t) (until - millis()) + 999) / 1000; }
static const char *const LOCK_KEY = "lock";

// Local time minus UTC, in minutes. The clock runs on in deep sleep, but the time zone only comes with Home
// Assistant's time, a moment after waking: this remembers it for that moment.
static const int NO_OFFSET = 9999;
RTC_DATA_ATTR static int utc_offset = NO_OFFSET;

void OrbitRemote::check_hours_() {
  bool in = true;  // also while the time is not known: better locked than not
  if (this->lock_from_ != this->lock_to_ && this->clock_ != nullptr) {
    ESPTime t = this->clock_->now();
    if (t.is_valid()) {
      int utc = (int) (t.timestamp / 60 % 1440);
      if (this->time_synced_)
        utc_offset = t.hour * 60 + t.minute - utc;
      if (utc_offset != NO_OFFSET) {
        int m = (utc + utc_offset + 2 * 1440) % 1440, from = this->lock_from_, to = this->lock_to_;
        in = from < to ? m >= from && m < to : m >= from || m < to;  // the second: over midnight
      }
    }
  }
  if (in == this->lock_hours_)
    return;
  this->lock_hours_ = in;
  if (!in && this->screen_ == PIN)
    this->close_pin_();
  this->dirty_ = true;
}

bool OrbitRemote::load_lock_(const std::string &text) {
  if (text == this->lock_text_ || text.rfind("v1|", 0) != 0)
    return false;
  std::vector<std::string> part;
  size_t from = 3;
  while (true) {
    size_t to = text.find('|', from);
    part.push_back(text.substr(from, to == std::string::npos ? to : to - from));
    if (to == std::string::npos)
      break;
    from = to + 1;
  }
  if (part.size() < 4)
    return false;
  const std::string &code = part[2];
  bool ok = code.size() == 3 && code.find_first_not_of("0123456789") == std::string::npos;
  this->lock_text_ = text;
  this->lock_on_ = part[0] == "1" && ok;  // never a lock that no code opens
  this->lock_kinds_ = (uint8_t) atoi(part[1].c_str());
  this->lock_code_ = ok ? code : "";
  this->cooldown_ = part[3] == "1";
  bool hours = part.size() >= 6;
  this->lock_from_ = hours ? atoi(part[4].c_str()) : 0;
  this->lock_to_ = hours ? atoi(part[5].c_str()) : 0;
  this->check_hours_();
  return true;
}

void OrbitRemote::set_lock(const std::string &text) {
  // sent again on every connection: the same settings must not lock a knob that is in use
  if (!this->load_lock_(text))
    return;
  nvs_handle_t h;
  bool ok = nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK;
  if (ok) {
    ok = nvs_set_blob(h, LOCK_KEY, text.data(), text.size()) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
  }
  ESP_LOGI(TAG, "Child lock %s, cooldown %s%s", this->lock_on_ ? "on" : "off", this->cooldown_ ? "on" : "off",
           ok ? "" : ": could not write to flash");
  this->pin_wrong_ = 0;
  this->pin_until_ = this->cool_until_ = 0;
  this->relock();
}

void OrbitRemote::relock() {
  this->unlocked_ = false;
  if (this->screen_ == PIN)
    this->close_pin_();
  this->dirty_ = true;
}

bool OrbitRemote::locked_(Kind k) const {
  return this->lock_on_ && this->lock_hours_ && !this->unlocked_ && (this->lock_kinds_ & (1 << (k == ALL_LIGHTS ? LIGHT : k)));
}

// whoever knows the code does not have to wait
bool OrbitRemote::cooling_(Kind k) const {
  return this->cooldown_ && !(this->lock_on_ && this->unlocked_) && (k == LIGHT || k == ALL_LIGHTS || k == BLIND) &&
         still(this->cool_until_);
}

bool OrbitRemote::allowed_(Kind k, bool cooldown) {
  if (this->locked_(k)) {
    this->open_pin_();
    return false;
  }
  if (cooldown && this->cooling_(k)) {
    this->feedback_kind_(1);
    return false;
  }
  return true;
}

void OrbitRemote::note_switch_(Kind k) {
  if (!this->cooldown_ || (this->lock_on_ && this->unlocked_) || (k != LIGHT && k != ALL_LIGHTS && k != BLIND))
    return;
  uint32_t now = millis();
  if (this->switched_n_ == BURST) {
    for (int i = 1; i < BURST; i++)
      this->switched_[i - 1] = this->switched_[i];
    this->switched_n_--;
  }
  this->switched_[this->switched_n_++] = now;
  if (this->switched_n_ == BURST && now - this->switched_[0] <= BURST_MS) {
    this->cool_until_ = now + COOL_MS;
    this->switched_n_ = 0;
    this->dirty_ = true;
  }
}

void OrbitRemote::open_pin_() {
  this->pin_from_ = this->screen_;
  this->pin_sel_ = this->sel_;
  this->screen_ = PIN;
  this->sel_ = 0;
  this->anim_off_ = 0;
  this->pin_.clear();
  this->pin_bad_ = false;
  this->feedback_kind_(1);
  this->dirty_ = true;
}

void OrbitRemote::close_pin_() {
  this->screen_ = this->pin_from_;
  this->sel_ = this->pin_sel_;
  this->anim_off_ = 0;
  this->pin_.clear();
  this->dirty_ = true;
}

void OrbitRemote::pin_digit_(int digit) {
  this->dirty_ = true;
  if (still(this->pin_until_)) {
    this->feedback_kind_(1);
    return;
  }
  this->pin_bad_ = false;
  this->pin_ += (char) ('0' + digit);
  this->feedback_kind_(2);
  if (this->pin_.size() < 3)
    return;
  if (this->pin_ == this->lock_code_) {
    this->unlocked_ = true;
    this->pin_wrong_ = 0;
    this->close_pin_();
    return;
  }
  this->pin_.clear();
  this->pin_bad_ = true;
  this->set_timeout("wrong1", 150, [this]() { this->feedback_kind_(1); });
  this->set_timeout("wrong2", 350, [this]() { this->feedback_kind_(1); });
  if (++this->pin_wrong_ >= PIN_TRIES) {
    this->pin_wrong_ = 0;
    this->pin_until_ = millis() + PIN_WAIT_MS;
  }
}

static lv_point_t touch_point() {
  lv_point_t p{0, 0};
  lv_indev_t *indev = lv_indev_active();
  if (indev != nullptr)
    lv_indev_get_point(indev, &p);
  return p;
}

void OrbitRemote::on_browse_click_(lv_event_t *e) {
  auto *self = static_cast<OrbitRemote *>(lv_event_get_user_data(e));
  lv_point_t p = touch_point();
  float dx = p.x - 180, dy = p.y - 180;
  if (hypotf(dx, dy) < 70)
    return;
  int n = std::min(self->slot_count_(), (int) MAX_SLICES);
  if (n == 0)
    return;
  // which slice: the selected one spans -sel_w/2..sel_w/2 at 12 o'clock, the rest follow clockwise
  float a = atan2f(dx, -dy) * 180.0f / (float) M_PI;
  float half = self->sel_w_ / 2;
  if (a < -half)
    a += 360;
  int k = 0;
  if (n > 1 && a >= half) {
    float other = (360 - self->sel_w_) / (n - 1);
    k = std::min(n - 1, 1 + (int) ((a - half) / other));
  }
  self->open_slot_((self->sel_ + k) % n);
}
void OrbitRemote::on_back_click_(lv_event_t *e) { static_cast<OrbitRemote *>(lv_event_get_user_data(e))->back_(); }
void OrbitRemote::on_button_click_(lv_event_t *e) {
  auto *self = static_cast<OrbitRemote *>(lv_event_get_user_data(e));
  lv_obj_t *t = (lv_obj_t *) lv_event_get_current_target(e);
  if (millis() - self->last_swipe_ < 400)
    return;
  for (int b = 0; b < 3; b++)
    if (self->btn_[b] == t)
      self->button_(self->btn_action_[b]);
}
// a swipe left or right on the adjust screen: the next or previous page
void OrbitRemote::on_gesture_(lv_event_t *e) {
  auto *self = static_cast<OrbitRemote *>(lv_event_get_user_data(e));
  if (self->screen_ != ADJUST)
    return;
  lv_indev_t *indev = lv_indev_active();
  if (indev == nullptr)
    return;
  lv_dir_t dir = lv_indev_get_gesture_dir(indev);
  if (dir == LV_DIR_LEFT)
    self->swipe_(1);
  else if (dir == LV_DIR_RIGHT)
    self->swipe_(-1);
}

// ---------- drawing ----------

void OrbitRemote::setup() {
  // the child lock from last time, so it holds before Home Assistant is connected
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    size_t len = 0;
    if (nvs_get_blob(h, LOCK_KEY, nullptr, &len) == ESP_OK && len > 0 && len < 64) {
      std::string text(len, 0);
      if (nvs_get_blob(h, LOCK_KEY, text.data(), &len) == ESP_OK)
        this->load_lock_(text);
    }
    nvs_close(h);
  }
  // the vibration's task, above the main loop's priority so a click is felt while a picture is being drawn
  this->feedback_queue_ = xQueueCreate(8, sizeof(int8_t));
  if (this->feedback_queue_ == nullptr ||
      xTaskCreate(feedback_task_, "vibration", 4096, this, 5, nullptr) != pdPASS) {
    ESP_LOGE(TAG, "Could not start the vibration's task");
    this->mark_failed();
    return;
  }
  if (this->knob_ != nullptr)
    this->knob_->set_step_hook(on_step_, this);
  this->build_();
}

void OrbitRemote::on_refr_(lv_event_t *e) {
  auto *self = static_cast<OrbitRemote *>(lv_event_get_user_data(e));
  uint32_t now = micros();
  lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_REFR_START) {
    self->refr_start_ = now;
    return;
  }
  if (code == LV_EVENT_FLUSH_START) {
    self->flush_start_ = now;
    return;
  }
  if (code == LV_EVENT_FLUSH_FINISH) {
    self->flush_sum_ += now - self->flush_start_;
    return;
  }
  uint32_t us = now - self->refr_start_;
  self->refr_sum_ += us;
  self->refr_max_ = std::max(self->refr_max_, us);
  self->refr_n_++;
  if (millis() - self->refr_log_ >= 1000) {
    if (self->refr_n_ >= 5)
      ESP_LOGD(TAG, "Drew %u frames in %.1f s: %.1f ms each (%.1f ring, %.1f sending), longest %.1f ms",
               (unsigned) self->refr_n_, (millis() - self->refr_log_) / 1000.0f,
               self->refr_sum_ / 1000.0f / self->refr_n_, self->paint_sum_ / 1000.0f / self->refr_n_,
               self->flush_sum_ / 1000.0f / self->refr_n_, self->refr_max_ / 1000.0f);
    self->refr_log_ = millis();
    self->refr_n_ = self->refr_sum_ = self->refr_max_ = self->flush_sum_ = self->paint_sum_ = 0;
  }
}

static lv_obj_t *make_round(lv_obj_t *parent, int size, uint32_t bg) {
  lv_obj_t *o = make_box(parent);
  lv_obj_set_size(o, size, size);
  lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  return o;
}
static lv_obj_t *make_row(lv_obj_t *parent, int gap, lv_flex_align_t cross = LV_FLEX_ALIGN_CENTER) {
  lv_obj_t *row = make_box(parent);
  lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, cross, cross);
  lv_obj_set_style_pad_column(row, gap, 0);
  return row;
}

void OrbitRemote::build_() {
  this->scr_ = lv_obj_create(nullptr);
  lv_obj_remove_style_all(this->scr_);
  lv_obj_set_style_bg_color(this->scr_, lv_color_hex(BG), 0);
  lv_obj_set_style_bg_opa(this->scr_, LV_OPA_COVER, 0);
  lv_obj_remove_flag(this->scr_, LV_OBJ_FLAG_SCROLLABLE);

  // everything round lies below the texts and buttons, and is drawn by the painter
  if (!this->painter_.setup(ps_alloc)) {
    ESP_LOGE(TAG, "Not enough memory to draw the ring");
    this->mark_failed();
    return;
  }
  this->canvas_ = make_box(this->scr_);
  lv_obj_set_size(this->canvas_, 360, 360);
  lv_obj_add_event_cb(this->canvas_, on_canvas_, LV_EVENT_COVER_CHECK, this);
  lv_obj_add_event_cb(this->canvas_, on_canvas_, LV_EVENT_DRAW_MAIN, this);

  // ----- browse: the ring of rooms, of a room's things, or of a group's lights -----
  this->browse_ = make_box(this->scr_);
  lv_obj_set_size(this->browse_, 360, 360);
  lv_obj_add_flag(this->browse_, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(this->browse_, on_browse_click_, LV_EVENT_CLICKED, this);
  // its texts and icons move with the ring, so the painter draws them too, from stencils made with these two
  this->stencil_label_ = make_label(this->scr_, this->f_small_, 0xFFFFFF);
  show(this->stencil_label_, false);
  this->stencil_canvas_ = lv_canvas_create(this->scr_);
  show(this->stencil_canvas_, false);

  // the hub: what is shown, and the way back
  this->hub_ = make_round(this->browse_, 140, HUB);
  lv_obj_align(this->hub_, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_opa(this->hub_, LV_OPA_TRANSP, 0);  // the painter draws it; this one takes the taps
  lv_obj_add_flag(this->hub_, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(this->hub_, on_back_click_, LV_EVENT_CLICKED, this);
  lv_obj_set_flex_flow(this->hub_, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(this->hub_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(this->hub_, 3, 0);
  this->hub_name_ = make_label(this->hub_, this->f_title_, TEXT);
  lv_obj_set_width(this->hub_name_, 118);
  lv_label_set_long_mode(this->hub_name_, LV_LABEL_LONG_MODE_DOTS);
  lv_obj_t *row = make_row(this->hub_, 6);
  this->hub_temp_ = make_label(row, this->f_small_, BG);
  lv_obj_set_style_bg_opa(this->hub_temp_, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(this->hub_temp_, 9, 0);
  lv_obj_set_style_pad_hor(this->hub_temp_, 7, 0);
  lv_obj_set_style_pad_ver(this->hub_temp_, 1, 0);
  this->hub_sub_ = make_label(row, this->f_text_, MUTED);
  // the code's digits so far
  this->pin_row_ = make_row(this->hub_, 10);
  lv_obj_set_style_pad_top(this->pin_row_, 4, 0);
  for (int d = 0; d < 3; d++) {
    this->pin_dot_[d] = make_round(this->pin_row_, 10, TEXT);
    lv_obj_set_style_border_color(this->pin_dot_[d], lv_color_hex(MUTED), 0);
    lv_obj_set_style_border_width(this->pin_dot_[d], 1, 0);
  }
  show(this->pin_row_, false);
  lv_obj_t *foot = make_row(this->hub_, 6);
  lv_obj_set_style_pad_top(foot, 4, 0);
  this->hub_dot_ = make_round(foot, 8, DIM);
  this->hub_foot_ = make_label(foot, this->f_small_, DIM);
  this->hub_batt_ = make_label(this->hub_, this->f_small_, DIM);
  show(this->hub_batt_, false);

  // ----- adjust: one thing. The knob sets the value; touch only goes back, switches pages and presses
  // the buttons -----
  this->adjust_ = make_box(this->scr_);
  lv_obj_set_size(this->adjust_, 360, 360);
  lv_obj_add_flag(this->adjust_, LV_OBJ_FLAG_CLICKABLE);
  // swipes on anything in it (the centre, the buttons) end up here: LVGL passes a swipe up to the first
  // parent that does not pass it on
  lv_obj_remove_flag(this->adjust_, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_add_event_cb(this->adjust_, on_gesture_, LV_EVENT_GESTURE, this);
  show(this->adjust_, false);

  this->page_label_ = make_label(this->adjust_, this->f_small_, MUTED);
  lv_obj_set_style_text_letter_space(this->page_label_, 1, 0);
  lv_obj_align(this->page_label_, LV_ALIGN_TOP_MID, 0, 46);
  this->dots_ = make_row(this->adjust_, 8);
  lv_obj_align(this->dots_, LV_ALIGN_TOP_MID, 0, 66);
  for (int d = 0; d < 4; d++)
    this->dot_page_[d] = make_round(this->dots_, 8, DIM);
  // scenes: the slots' numbers inside the arc
  for (int n = 0; n < 3; n++) {
    this->slot_num_[n] = make_label(this->adjust_, this->f_text_, DIM);
    lv_label_set_text(this->slot_num_[n], std::to_string(n + 1).c_str());
    // the top slot's number goes under the page dots, clear of the page's name
    int nr = n == 1 ? 97 : 122;
    lv_obj_align(this->slot_num_[n], LV_ALIGN_CENTER, px(-90 + n * 90, nr), py(-90 + n * 90, nr));
    show(this->slot_num_[n], false);
  }

  this->centre_ = make_round(this->adjust_, 176, HUB);
  lv_obj_align(this->centre_, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_opa(this->centre_, LV_OPA_TRANSP, 0);  // the painter draws it; this one takes the taps
  lv_obj_add_flag(this->centre_, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(this->centre_, on_back_click_, LV_EVENT_CLICKED, this);
  lv_obj_set_flex_flow(this->centre_, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(this->centre_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(this->centre_, 2, 0);
  this->back_line_ = make_label(this->centre_, this->f_small_, DIM);
  lv_obj_set_width(this->back_line_, 140);
  lv_label_set_long_mode(this->back_line_, LV_LABEL_LONG_MODE_DOTS);
  this->adj_name_ = make_label(this->centre_, this->f_name_, TEXT);
  lv_obj_set_width(this->adj_name_, 150);
  lv_label_set_long_mode(this->adj_name_, LV_LABEL_LONG_MODE_DOTS);
  lv_obj_t *vrow = make_row(this->centre_, 3, LV_FLEX_ALIGN_END);
  this->vrow_ = vrow;
  // scenes: a small ring with a piece per light, in its saved colour
  this->prev_box_ = make_box(this->centre_);
  lv_obj_set_size(this->prev_box_, 60, 60);
  for (int k = 0; k < MAX_PREV; k++) {
    this->prev_[k] = make_wedge(this->prev_box_);
    lv_obj_add_flag(this->prev_[k], LV_OBJ_FLAG_GESTURE_BUBBLE);
  }
  show(this->prev_box_, false);
  this->adj_value_ = make_label(vrow, this->f_value_, TEXT);
  this->adj_unit_ = make_label(vrow, this->f_name_, TEXT);
  lv_obj_set_style_pad_bottom(this->adj_unit_, 6, 0);
  this->adj_sub_ = make_label(this->centre_, this->f_text_, MUTED);
  lv_obj_set_style_max_width(this->adj_sub_, 150, 0);
  lv_label_set_long_mode(this->adj_sub_, LV_LABEL_LONG_MODE_DOTS);
  lv_obj_set_style_radius(this->adj_sub_, 10, 0);
  this->adj_date_ = make_label(this->centre_, this->f_small_, DIM);
  show(this->adj_date_, false);

  for (int b = 0; b < 3; b++) {
    this->btn_[b] = make_round(this->adjust_, 44, BTN);
    lv_obj_set_style_border_color(this->btn_[b], lv_color_hex(0x2A3542), 0);
    lv_obj_set_style_border_width(this->btn_[b], 1, 0);
    lv_obj_add_flag(this->btn_[b], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(this->btn_[b], 6);
    lv_obj_add_event_cb(this->btn_[b], on_button_click_, LV_EVENT_CLICKED, this);
    this->btn_icon_[b] = make_label(this->btn_[b], this->f_icons_, TEXT);
    lv_obj_center(this->btn_icon_[b]);
  }

  // heating: how far the valve is open
  this->pill_ = make_box(this->adjust_);
  lv_obj_set_size(this->pill_, 128, 34);
  lv_obj_align(this->pill_, LV_ALIGN_CENTER, 0, 131);
  lv_obj_set_style_radius(this->pill_, 17, 0);
  lv_obj_set_style_clip_corner(this->pill_, true, 0);
  lv_obj_set_style_bg_color(this->pill_, lv_color_hex(0x141C26), 0);
  lv_obj_set_style_bg_opa(this->pill_, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(this->pill_, 1, 0);
  this->pill_bar_ = make_box(this->pill_);
  lv_obj_set_height(this->pill_bar_, 34);
  lv_obj_align(this->pill_bar_, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_set_style_bg_color(this->pill_bar_, lv_color_hex(0x944F37), 0);
  lv_obj_set_style_bg_opa(this->pill_bar_, LV_OPA_COVER, 0);
  this->pill_text_ = make_label(this->pill_, this->f_text_, TEXT);
  lv_obj_center(this->pill_text_);

  // how long the display takes to draw a frame, logged while it is busy (for tuning the glide)
  lv_display_t *disp = lv_display_get_default();
  lv_display_add_event_cb(disp, on_refr_, LV_EVENT_REFR_START, this);
  lv_display_add_event_cb(disp, on_refr_, LV_EVENT_REFR_READY, this);
  lv_display_add_event_cb(disp, on_refr_, LV_EVENT_FLUSH_START, this);
  lv_display_add_event_cb(disp, on_refr_, LV_EVENT_FLUSH_FINISH, this);

  lv_screen_load(this->scr_);
  this->built_ = true;
  this->dirty_ = true;
}

void OrbitRemote::on_canvas_(lv_event_t *e) {
  auto *self = static_cast<OrbitRemote *>(lv_event_get_user_data(e));
  if (lv_event_get_code(e) == LV_EVENT_COVER_CHECK) {
    // it fills the whole screen, so LVGL starts here and draws nothing below; that also means nothing of LVGL's
    // is still waiting to be drawn when the painter writes into the picture
    lv_event_set_cover_res(e, LV_COVER_RES_COVER);
    return;
  }
  lv_layer_t *layer = lv_event_get_layer(e);
  const lv_area_t &clip = layer->_clip_area, &buf = layer->buf_area;
  lv_area_t a = {std::max(clip.x1, buf.x1), std::max(clip.y1, buf.y1), std::min(clip.x2, buf.x2),
                 std::min(clip.y2, buf.y2)};
  if (layer->draw_buf == nullptr || a.x1 > a.x2 || a.y1 > a.y2)
    return;
  uint32_t start = micros();
  auto *px = (uint16_t *) lv_draw_layer_go_to_xy(layer, a.x1 - layer->buf_area.x1, a.y1 - layer->buf_area.y1);
  self->painter_.draw(px, layer->draw_buf->header.stride / 2, a.x1, a.y1, a.x2, a.y2,
                      layer->color_format == LV_COLOR_FORMAT_RGB565_SWAPPED);
  self->paint_sum_ += micros() - start;
}

// A text as the painter needs it. LVGL draws it once, white on black, and it is kept.
const RingPainter::Stencil *OrbitRemote::stencil_(const std::string &text, const lv_font_t *font, int width) {
  std::string key = std::to_string((uintptr_t) font) + "/" + std::to_string(width) + "/" + text;
  auto known = this->stencils_.find(key);
  if (known != this->stencils_.end())
    return &known->second;
  RingPainter::Stencil &out = this->stencils_[key];
  out = {0, 0, 0, 0, nullptr};
  lv_obj_t *label = this->stencil_label_;
  lv_obj_set_width(label, width);
  lv_obj_set_style_text_font(label, font, 0);
  lv_label_set_text(label, text.c_str());
  lv_obj_update_layout(label);
  const int w = width, h = lv_obj_get_height(label);
  lv_draw_buf_t *buf = w > 0 && h > 0 ? lv_draw_buf_create(w, h, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO) : nullptr;
  if (buf == nullptr)
    return &out;
  lv_canvas_set_draw_buf(this->stencil_canvas_, buf);
  lv_canvas_fill_bg(this->stencil_canvas_, lv_color_black(), LV_OPA_COVER);
  lv_layer_t layer;
  lv_canvas_init_layer(this->stencil_canvas_, &layer);
  lv_draw_label_dsc_t dsc;
  lv_draw_label_dsc_init(&dsc);
  dsc.font = font;
  dsc.color = lv_color_white();
  dsc.align = LV_TEXT_ALIGN_CENTER;
  dsc.text = text.c_str();
  lv_area_t area = {0, 0, w - 1, h - 1};
  lv_draw_label(&layer, &dsc, &area);
  lv_canvas_finish_layer(this->stencil_canvas_, &layer);
  // only the part that has anything in it
  int x1 = w, y1 = h, x2 = -1, y2 = -1;
  auto cover = [&](int x, int y) -> int {  // green has the most steps, 0-63
    return (((const uint16_t *) (buf->data + y * buf->header.stride))[x] >> 5 & 0x3F) * 32 / 63;
  };
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      if (cover(x, y) == 0)
        continue;
      x1 = std::min(x1, x);
      x2 = std::max(x2, x);
      y1 = std::min(y1, y);
      y2 = std::max(y2, y);
    }
  }
  if (x2 >= 0)
    out.cover = (uint8_t *) ps_alloc((x2 - x1 + 1) * (y2 - y1 + 1));
  if (out.cover != nullptr) {
    // from the text's middle, as the painter is given that
    out.x = x1 - w / 2;
    out.y = y1 - h / 2;
    out.w = x2 - x1 + 1;
    out.h = y2 - y1 + 1;
    for (int y = 0; y < out.h; y++)
      for (int x = 0; x < out.w; x++)
        out.cover[y * out.w + x] = cover(x1 + x, y1 + y);
  }
  lv_canvas_set_draw_buf(this->stencil_canvas_, nullptr);
  lv_draw_buf_destroy(buf);
  return &out;
}

// a text with its middle at x, y from the middle of the screen
void OrbitRemote::put_(const std::string &text, const lv_font_t *font, int width, int x, int y, uint32_t colour,
                       uint8_t opacity) {
  this->painter_.stencil(this->stencil_(text, font, width), 180 + x, 180 + y, colour, opacity);
}

// the painter's shapes are complete: have the parts redrawn that look different now
void OrbitRemote::paint_() {
  RingPainter::Box box[RingPainter::MAX_BOXES];
  int n = this->painter_.commit(box);
  for (int i = 0; i < n; i++) {
    lv_area_t a = {box[i].x1, box[i].y1, box[i].x2, box[i].y2};
    lv_obj_invalidate_area(this->canvas_, &a);
  }
}

float OrbitRemote::anim_offset_() const { return this->anim_off_; }

// the ring closes a fixed share of the remaining distance each moment: quick at first, settling gently, and
// a long way to go (a fast spin) takes longer
void OrbitRemote::glide_() {
  uint32_t now = millis();
  float dt = std::min<uint32_t>(now - this->anim_last_, 100);
  this->anim_last_ = now;
  if (this->anim_off_ == 0)
    return;
  this->anim_off_ *= expf(-dt / GLIDE_TAU_MS);
  if (std::fabs(this->anim_off_) < 0.5f)
    this->anim_off_ = 0;
  this->dirty_ = true;
}

void OrbitRemote::loop() {
  if (!this->built_)
    return;
  this->glide_();
  // in use: the main loop runs without its usual 16 ms pauses, so a click is on screen as soon as possible
  bool fast = this->last_used_ != 0 && millis() - this->last_used_ < 1000;
  if (fast != this->fast_on_) {
    this->fast_on_ = fast;
    if (fast)
      this->fast_.start();
    else
      this->fast_.stop();
  }
  // the clock on the home screen: redraw when the minute changes
  if (this->clock_ != nullptr && this->screen_ == HOME) {
    ESPTime t = this->clock_->now();
    if (t.is_valid() && t.minute != this->last_minute_) {
      this->last_minute_ = t.minute;
      this->dirty_ = true;
    }
  }
  // the child lock's hours begin or end
  if (millis() - this->hours_checked_ >= 1000) {
    this->hours_checked_ = millis();
    this->check_hours_();
  }
  // a countdown on screen moves by itself, and goes when it is over
  bool waiting = this->cooling_(LIGHT) || (this->screen_ == PIN && still(this->pin_until_));
  if (waiting != this->waiting_ || (waiting && millis() - this->wait_drawn_ >= 250)) {
    this->waiting_ = waiting;
    this->wait_drawn_ = millis();
    this->dirty_ = true;
  }
  if (!this->dirty_)
    return;
  uint32_t now = millis();
  if (now - this->last_render_ < 15)
    return;  // no more often than the display refreshes (16 ms); a fast knob is drawn at its latest step
  this->last_render_ = now;
  this->dirty_ = false;
  this->render_();
}

void OrbitRemote::render_() {
  bool adj = this->screen_ == ADJUST && !this->rooms_.empty();
  show(this->browse_, !adj);
  show(this->adjust_, adj);
  show(this->pin_row_, this->screen_ == PIN);
  // brightness and temperature texts add up: start over now and then
  if (this->stencils_.size() > 250) {
    this->painter_.forget();
    for (auto &t : this->stencils_)
      free(t.second.cover);
    this->stencils_.clear();
  }
  if (this->screen_ == PIN)
    this->render_pin_();
  else if (adj)
    this->render_adjust_();
  else
    this->render_browse_();
  // the cooldown: a thin ring at the edge that runs out
  if (this->screen_ != PIN && this->cooling_(LIGHT))
    this->painter_.wedge(0, 360.0f * (this->cool_until_ - millis()) / COOL_MS, 173, 179, KIND_COLOUR[LIGHT]);
  this->paint_();
  this->expect_();
}

void OrbitRemote::span_(int i, int n, float sel_w, float &a0, float &a1) const {
  if (n == 1) {
    a0 = -180;
    a1 = 180;
    return;
  }
  float off = this->anim_offset_();
  int k = ((i - this->sel_) % n + n) % n;
  float other = (360 - sel_w) / (n - 1);
  float b0 = k == 0 ? -sel_w / 2 : sel_w / 2 + (k - 1) * other;
  float b1 = k == 0 ? sel_w / 2 : b0 + other;
  a0 = b0 + off;
  a1 = b1 + off;
}

// the code screen borrows the ring's labels, with bigger digits
void OrbitRemote::render_pin_() {
  const int n = 10, r0 = 76, r1 = 168;
  const float sel_w = 64, mid = (r0 + r1) / 2.0f;
  this->sel_w_ = sel_w;
  this->painter_.begin(BG);
  this->painter_.ring(0, 69, HUB);
  this->painter_.ring(69, 70, HUB_EDGE);
  bool wait = still(this->pin_until_);
  float sel_a0 = 0, sel_a1 = 0;
  uint32_t sel_fill = WEDGE;
  char b[24];
  for (int i = 0; i < n; i++) {
    float a0, a1;
    this->span_(i, n, sel_w, a0, a1);
    bool is_sel = i == this->sel_;
    uint32_t fill = mixw(FLOOR_HUES[5], wait ? 0.12f : is_sel ? 0.5f : (i % 2 ? 0.28f : 0.2f));
    snprintf(b, sizeof(b), "%d", i);
    if (is_sel) {
      sel_a0 = a0;
      sel_a1 = a1;
      sel_fill = fill;
      this->put_(b, this->f_title_, NAME_W, 0, (int) -mid, wait ? DIM : TEXT);
      continue;
    }
    float c = (a0 + a1) / 2;
    this->painter_.wedge(a0, a1 - 1, r0, r1, fill);
    this->put_(b, this->f_title_, NAME_W, px(c, mid), py(c, mid), wait ? DIM : TEXT, NAME_OPACITY);
  }
  this->painter_.wedge(sel_a0 - 1, sel_a1, r0 - 2, r1 + 2, wait ? DIM : TEXT);
  this->painter_.wedge(sel_a0, sel_a1 - 1, r0, r1, sel_fill);
  this->put_(I_POINTER, this->f_icons_, NAME_W, 0, POINTER_Y, TEXT);
  show(this->hub_temp_, false);
  show(this->hub_dot_, false);
  show(this->hub_batt_, false);
  set_text(this->hub_name_, "Locked");
  set_font(this->hub_name_, this->f_title_);
  if (wait)
    snprintf(b, sizeof(b), "Wait %d s", seconds_left(this->pin_until_));
  else
    snprintf(b, sizeof(b), "%s", this->pin_bad_ ? "Wrong code" : "Enter code");
  set_text(this->hub_sub_, b);
  for (int d = 0; d < 3; d++)
    set_bg_opa(this->pin_dot_[d], d < (int) this->pin_.size() ? LV_OPA_COVER : LV_OPA_TRANSP);
  set_text(this->hub_foot_, "‹ back");
}

void OrbitRemote::render_browse_() {
  bool home = this->screen_ == HOME;
  int n = std::min(this->slot_count_(), (int) MAX_SLICES);
  if (n > 0)
    this->sel_ = std::min(this->sel_, n - 1);
  float sel_w = n == 0 ? 64 : n <= 5 ? 360.0f / n : 64;
  this->sel_w_ = sel_w;
  float other = n > 1 ? (360 - sel_w) / (n - 1) : 0;
  int r0 = 76, r1 = home ? 160 : 168;
  float mid = (r0 + r1) / 2.0f, gap = n > 1 ? 1.0f : 0;
  uint32_t sel_fill = WEDGE;
  float sel_a0 = 0, sel_a1 = 0;

  this->painter_.begin(BG);
  this->painter_.ring(0, 69, HUB);
  this->painter_.ring(69, 70, HUB_EDGE);
  // these lie above the slices, so they are added after them
  struct Level {
    float a0, a1;
    uint32_t colour;
  };
  std::vector<Level> levels;
  for (int i = 0; i < n; i++) {
    float a0, a1;
    this->span_(i, n, sel_w, a0, a1);
    bool is_sel = i == this->sel_;
    float c = (a0 + a1) / 2;
    uint32_t fill;
    Kind kind = LIGHT;
    bool active = false;
    if (home) {
      fill = mixw(this->floors_[this->rooms_[i].floor].hue, is_sel ? 0.5f : (i % 2 ? 0.39f : 0.31f));
    } else {
      // quiet slices in the floor's colour, like the floors ring; what is on shows in the icon and the rim
      kind = this->slot_kind_(i);
      active = this->slot_active_(i);
      fill = mixw(this->floors_[this->rooms_[this->room_].floor].hue, is_sel ? 0.36f : (i % 2 ? 0.24f : 0.18f));
    }
    if (is_sel)
      sel_fill = fill;
    if (is_sel) {
      sel_a0 = a0;
      sel_a1 = a1;
    } else {
      this->painter_.wedge(a0, a1 - gap, r0, r1, fill);
    }
    int it = home ? -1 : this->slot_item_(i);
    const Item *thing = it >= 0 ? &this->items_[it] : nullptr;
    uint32_t kc = KIND_COLOUR[kind];
    if (thing != nullptr && kind == HEAT && !std::isnan(thing->cur) && !std::isnan(thing->target))
      kc = temp_col(thing->cur - thing->target);
    if (!home && !is_sel && other >= 16) {
      // the icon: lit in its kind's colour when on, grey when off
      bool group = thing != nullptr && !thing->members.empty();
      this->put_(group ? ICON[ALL_LIGHTS] : ICON[kind], this->f_icons_, NAME_W, px(c, mid + 4), py(c, mid + 4),
                 active ? kc : 0x4A5665);
      // a group: how many of its lights are on, under the icon
      if (group && other >= 24 && !this->locked_(kind)) {
        char g[12];
        snprintf(g, sizeof(g), "%d/%u", this->members_on_(it), (unsigned) thing->members.size());
        this->put_(g, this->f_small_, NAME_W, px(c, mid - 22), py(c, mid - 22), active ? MUTED : 0x4A5665,
                   NAME_OPACITY);
      }
      // locked: a padlock there instead
      if (this->locked_(kind))
        this->put_(PADLOCK, this->f_small_, NAME_W, px(c, mid - 22), py(c, mid - 22), MUTED, NAME_OPACITY);
    }
    if (thing != nullptr) {
      // along the rim: how bright, how far open, how loud, how far the valve is open
      float frac = 0;
      uint32_t lc = KIND_COLOUR[kind];
      if (kind == LIGHT)
        frac = thing->on ? (thing->dimmable || !thing->members.empty() ? thing->bri / 100.0f : 1.0f) : 0;
      else if (kind == BLIND)
        frac = thing->pos / 100.0f;
      else if (kind == SPEAKER)
        frac = thing->on ? thing->vol / 100.0f : 0;
      else if (kind == HEAT)
        frac = thing->valve > 0 ? thing->valve / 100.0f : 0;
      frac = std::max(0.0f, std::min(1.0f, frac));
      float w = (a1 - gap - a0) * frac;
      if (w >= 1 && thing->available)
        levels.push_back({a0, a0 + w, mixc(lc, fill, is_sel ? 1.0f : 0.8f)});
    }
    if (home && !is_sel && other >= 12) {
      // the name, level, in the middle of the slice (rotated text costs a third of every frame)
      float rl = mid - 6;
      this->put_(this->rooms_[i].name, this->f_small_, NAME_W, px(c, rl), py(c, rl), on_col(fill), NAME_OPACITY);
    }
    if (home) {
      // what is going on in the room: lights on, music playing, heating on; side by side near the rim
      bool act[3] = {this->lights_on_(i) > 0, this->room_has_(i, SPEAKER), this->room_has_(i, HEAT)};
      int count = act[0] + act[1] + act[2], k = 0;
      float rd = r1 - 10;
      for (int d = 0; d < 3; d++) {
        if (!act[d])
          continue;
        float off = (k++ - (count - 1) / 2.0f) * 10;  // across the slice
        float x = 180 + rd * sinf(rad(c)) + off * cosf(rad(c)), y = 180 - rd * cosf(rad(c)) + off * sinf(rad(c));
        this->painter_.disc(x, y, 4, BG);
        this->painter_.disc(x, y, 3, KIND_COLOUR[d == 0 ? LIGHT : d == 1 ? SPEAKER : HEAT]);
      }
    }
    if (home) {
      int f = this->rooms_[i].floor;
      bool pf = this->rooms_[(i - 1 + n) % n].floor != f, nf = this->rooms_[(i + 1) % n].floor != f;
      this->painter_.wedge(a0 + (pf ? 1 : 0), a1 - (nf ? 2 : 0), 164, 171, mixw(this->floors_[f].hue, 0.9f));
    }
  }
  // the selected slice and its outline above the others, so no neighbour covers the outline
  if (n > 1)
    this->painter_.wedge(sel_a0 - gap, sel_a1, r0 - 2, r1 + 2, TEXT);
  if (n > 0)
    this->painter_.wedge(sel_a0, sel_a1 - gap, r0, r1, sel_fill);
  for (const Level &l : levels)
    this->painter_.wedge(l.a0, l.a1, r1 - 7, r1, l.colour);

  // the selected slice's name and state, under the pointer
  if (n > 0) {
    std::string name = home ? this->rooms_[this->sel_].name : this->slot_name_(this->sel_);
    std::string sub = home ? this->room_sub_(this->sel_) : this->slot_sub_(this->sel_);
    if (!home && this->locked_(this->slot_kind_(this->sel_)))
      sub = std::string(PADLOCK) + " " + sub;
    uint32_t tc = on_col(sel_fill);
    this->put_(name, this->f_name_, 150, 0, (int) -(mid + 10), tc);
    this->put_(sub, this->f_small_, 150, 0, (int) -(mid - 12), tc);
  }
  this->put_(I_POINTER, this->f_icons_, NAME_W, 0, POINTER_Y, TEXT);

  // the hub
  char b[48];
  std::string name;
  bool temp = false, batt = false;
  show(this->hub_dot_, false);
  if (this->rooms_.empty()) {
    name = "Home";
    set_text(this->hub_sub_, "No rooms yet");
    set_text(this->hub_foot_, "");
  } else if (home) {
    // the time, the date, the knob's battery and the temperature outside
    ESPTime t = this->clock_ != nullptr ? this->clock_->now() : ESPTime{};
    if (t.is_valid()) {
      name = t.strftime("%H:%M");
      set_text(this->hub_sub_, t.strftime("%a %d %b").c_str());
    } else {
      name = "--:--";
      set_text(this->hub_sub_, "");
    }
    if (!std::isnan(this->outside_))
      snprintf(b, sizeof(b), "%.1f°", this->outside_);
    else
      b[0] = 0;
    set_text(this->hub_foot_, b);
    // the knob's battery, below; red when it needs charging
    batt = this->battery_ != nullptr && this->battery_->has_state() && !std::isnan(this->battery_->state);
    if (batt) {
      snprintf(b, sizeof(b), "%.0f %%", this->battery_->state);
      set_text(this->hub_batt_, b);
      set_text_colour(this->hub_batt_, this->battery_->state < 10 ? 0xFF4D4D : DIM);
    }
  } else if (this->group_ >= 0) {
    const Item &g = this->items_[this->group_];
    name = g.name;
    snprintf(b, sizeof(b), "%d of %u on", this->members_on_(this->group_), (unsigned) g.members.size());
    set_text(this->hub_sub_, b);
    set_text(this->hub_foot_, "‹ back");
  } else {
    const Room &r = this->rooms_[this->room_];
    name = r.name;
    int on = this->lights_on_(this->room_);
    if (on)
      snprintf(b, sizeof(b), "%d %s", on, on == 1 ? "light" : "lights");
    else
      snprintf(b, sizeof(b), "Lights off");
    set_text(this->hub_sub_, b);
    if (r.heat >= 0 && !std::isnan(this->items_[r.heat].cur)) {
      const Item &h = this->items_[r.heat];
      uint32_t bg = temp_col(h.cur - h.target);
      snprintf(b, sizeof(b), "%.1f°", h.cur);
      set_text(this->hub_temp_, b);
      set_bg_colour(this->hub_temp_, bg);
      set_text_colour(this->hub_temp_, on_col(bg));
      temp = true;
    }
    set_text(this->hub_foot_, "‹ back");
  }
  show(this->hub_temp_, temp);
  show(this->hub_batt_, batt);
  if (!home && this->cooling_(LIGHT)) {
    snprintf(b, sizeof(b), "Wait %d s", seconds_left(this->cool_until_));
    set_text(this->hub_sub_, b);
  }
  set_text(this->hub_name_, name.c_str());
  set_font(this->hub_name_, home && !this->rooms_.empty() ? this->f_clock_
                                              : name.size() > 10 ? this->f_name_ : this->f_title_);
}

void OrbitRemote::render_adjust_() {
  int i = this->slot_item_(this->slot_);
  Kind k = this->slot_kind_(this->slot_);
  Page page = this->page_kind_();
  auto pages = this->pages_();
  uint32_t kc = KIND_COLOUR[k];
  const Item *it = i >= 0 ? &this->items_[i] : nullptr;
  // follow Home Assistant while the knob is not in use
  bool held = it != nullptr ? millis() < it->hold_until : false;
  if (it == nullptr)
    for (int j : this->rooms_[this->room_].items)
      held |= this->items_[j].kind == LIGHT && millis() < this->items_[j].hold_until;
  if (!this->pending_ && !held)
    this->adj_ = this->current_value_();

  float lo = this->vmin_(), hi = this->vmax_(), v = this->adj_;
  float frac = hi > lo ? std::max(0.0f, std::min(1.0f, (v - lo) / (hi - lo))) : 0;
  float at_v = -135 + 270 * frac;  // where on the arc the value is
  this->painter_.begin(BG);
  this->painter_.ring(0, 87, HUB);
  this->painter_.ring(87, 88, HUB_EDGE);

  // the arc: a plain track with a fill, or the colours to choose from
  bool coloured = page == P_CT || page == P_HUE;
  bool scene = page == P_SCENE;
  auto dot = [this](float a, float r, uint32_t c) {
    this->painter_.disc(180 + 150 * sinf(rad(a)), 180 - 150 * cosf(rad(a)), r, c);
  };
  // dimmed while the value waits to be sent
  uint32_t fill = this->pending_ ? mixc(kc, BG, 0.45f) : kc;
  if (coloured) {
    for (int s = 0; s < SEGMENTS; s++) {
      float f = s / (float) (SEGMENTS - 1);
      uint32_t c = page == P_CT ? ct_col(f) : hue_col((int) (f * 360));
      this->painter_.wedge(-135 + s * 10.0f, -125 + s * 10.0f + 0.4f, 142, 158, c);
    }
  } else if (!scene) {
    this->painter_.wedge(-135, 135, 142, 158, TRACK);
    this->painter_.wedge(-135, at_v, 142, 158, fill);
    dot(-135, 8, frac > 0.002f ? fill : TRACK);  // the arc's round ends
    dot(135, 8, TRACK);
  }
  if (!scene) {
    dot(at_v, 11, this->pending_ ? DIM : BG);
    dot(at_v, 8, TEXT);
  }
  for (int n = 0; n < 3; n++)
    show(this->slot_num_[n], scene);
  show(this->vrow_, !scene);
  show(this->prev_box_, scene);
  show(this->adj_date_, scene);
  bool heat = k == HEAT;
  bool now_known = heat && !std::isnan(it->cur);
  uint32_t tc = heat ? temp_col(it->cur - it->target) : 0;
  if (now_known) {
    float fa = -135 + 270 * std::max(0.0f, std::min(1.0f, (it->cur - lo) / (hi - lo)));
    // a mark across the arc where the room's temperature is, edged in the background
    this->painter_.mark(fa, 1.6f, 134, 166, BG);
    this->painter_.mark(fa, 0.8f, 136, 164, tc);
  }

  bool locked = this->locked_(k);
  set_text(this->page_label_, locked ? (std::string(PADLOCK) + " " + PAGE_NAME[page]).c_str() : PAGE_NAME[page]);
  // without page dots: lower, clear of the arc
  place(this->page_label_, LV_ALIGN_TOP_MID, 0, pages.size() > 1 ? 46 : 60);
  show(this->dots_, pages.size() > 1);
  for (int d = 0; d < 4; d++) {
    show(this->dot_page_[d], d < (int) pages.size());
    if (d >= (int) pages.size())
      continue;
    uint32_t c = d == this->page_ ? TEXT : 0x4A5665;
    // the scenes' dot is a ring, so it is clear the light opens one page in
    bool ring = pages[d] == P_SCENE;
    set_bg_colour(this->dot_page_[d], c);
    set_bg_opa(this->dot_page_[d], ring ? LV_OPA_TRANSP : LV_OPA_COVER);
    set_border(this->dot_page_[d], c, ring ? 2 : 0);
  }

  std::string back = "‹ " + (this->group_ >= 0 ? this->items_[this->group_].name : this->rooms_[this->room_].name);
  set_text(this->back_line_, back.c_str());
  set_text(this->adj_name_, this->slot_name_(this->slot_).c_str());

  char b[64];
  uint32_t value_col = TEXT;
  if (heat) {
    snprintf(b, sizeof(b), "%.1f", v);
    set_text(this->adj_unit_, "°C");
  } else if (page == P_CT) {
    snprintf(b, sizeof(b), "%d", (int) v);
    set_text(this->adj_unit_, "K");
  } else if (page == P_HUE) {
    snprintf(b, sizeof(b), "%d", (int) v);
    set_text(this->adj_unit_, "°");
    value_col = hue_col((int) v);
  } else {
    snprintf(b, sizeof(b), "%d", (int) v);
    set_text(this->adj_unit_, "%");
  }
  set_text(this->adj_value_, b);
  set_text_colour(this->adj_value_, value_col);
  set_text_colour(this->adj_unit_, value_col);

  std::string sub;
  if (k == ALL_LIGHTS) {
    snprintf(b, sizeof(b), "%d of %d lights on", this->lights_on_(this->room_), this->lights_in_(this->room_));
    sub = b;
  } else if (page == P_CT)
    sub = v < 3000 ? "Warm white" : v < 4500 ? "Neutral white" : "Cool white";
  else if (page == P_HUE)
    sub = "Colour";
  else if (page == P_TILT)
    sub = v <= 0 ? "Slats closed" : v >= 100 ? "Slats open" : "Slats tilted";
  else if (k == LIGHT && !it->members.empty()) {
    snprintf(b, sizeof(b), "%d of %u on", this->members_on_(i), (unsigned) it->members.size());
    sub = b;
  } else if (k == LIGHT)
    sub = it->on ? "On" : "Off";
  else if (k == BLIND)
    sub = v <= 0 ? "Closed" : v >= 100 ? "Fully open" : "Open";
  else if (k == SPEAKER)
    sub = it->on ? (it->title.empty() ? "Playing" : it->title) : "Paused";
  else if (heat && !std::isnan(it->cur)) {
    snprintf(b, sizeof(b), "Now %.1f°", it->cur);
    sub = b;
  }
  if (it != nullptr && it->known && !it->available)
    sub = "Unavailable";
  if (scene)
    this->render_scene_(sub);
  if (this->cooling_(k)) {
    snprintf(b, sizeof(b), "Wait %d s", seconds_left(this->cool_until_));
    sub = b;
  }
  set_text(this->adj_sub_, sub.c_str());
  bool pill = heat && !sub.empty() && it->available;
  set_bg_opa(this->adj_sub_, pill ? LV_OPA_COVER : LV_OPA_TRANSP);
  set_bg_colour(this->adj_sub_, tc);
  set_text_colour(this->adj_sub_, pill ? on_col(tc) : MUTED);
  if (lv_obj_get_style_pad_left(this->adj_sub_, LV_PART_MAIN) != (pill ? 10 : 0)) {
    lv_obj_set_style_pad_hor(this->adj_sub_, pill ? 10 : 0, 0);
    lv_obj_set_style_pad_ver(this->adj_sub_, pill ? 2 : 0, 0);
  }

  // buttons in the gap at the bottom of the arc
  struct B {
    Action action;
    bool on;
  };
  std::vector<B> btns;
  if (k == ALL_LIGHTS)
    btns = {{A_POWER, this->lights_on_(this->room_) > 0}};
  else if (scene)
    btns = {{A_RESTORE, false}, {A_SAVE, this->confirm_slot_ == this->scene_sel_ && millis() < this->confirm_until_}};
  else if (k == LIGHT && !it->members.empty())
    btns = {{A_POWER, it->on}, {A_MEMBERS, false}};
  else if (k == LIGHT)
    btns = {{A_POWER, it->on}};
  else if (k == BLIND)
    btns = {{A_UP, false}, {A_STOP, false}, {A_DOWN, false}};
  else if (k == SPEAKER)
    btns = {{A_PREV, false}, {A_PLAY, it->on}, {A_NEXT, false}};
  static const float AT1[] = {180}, AT2[] = {192, 168}, AT3[] = {203, 180, 157};  // left to right
  const float *at = btns.size() == 1 ? AT1 : btns.size() == 2 ? AT2 : AT3;
  for (int bi = 0; bi < 3; bi++) {
    bool used = bi < (int) btns.size();
    show(this->btn_[bi], used);
    if (!used)
      continue;
    const B &bt = btns[bi];
    float r = btns.size() == 1 ? 136 : 134;
    this->btn_action_[bi] = bt.action;
    place(this->btn_[bi], LV_ALIGN_CENTER, px(at[bi], r), py(at[bi], r));
    set_bg_colour(this->btn_[bi], bt.on ? kc : BTN);
    set_text(this->btn_icon_[bi], bt.action == A_PLAY && bt.on ? I_PAUSE : ACTION_ICON[bt.action]);
    bool off = locked && bt.action != A_MEMBERS;
    set_text_colour(this->btn_icon_[bi], bt.on ? BG : off ? 0x4A5665 : TEXT);
  }
  if (scene && !this->scenes_[this->scene_sel_].set)
    set_text_colour(this->btn_icon_[0], 0x4A5665);  // nothing to restore

  // heating: the valve
  bool valve = heat && it->valve >= 0;
  show(this->pill_, valve);
  if (valve) {
    int pct = std::max(0, std::min(100, it->valve));
    if (lv_obj_get_style_width(this->pill_bar_, LV_PART_MAIN) != 128 * pct / 100)
      lv_obj_set_width(this->pill_bar_, 128 * pct / 100);
    show(this->pill_bar_, pct > 0);
    snprintf(b, sizeof(b), "Valve %d %%", pct);
    set_text(this->pill_text_, b);
    set_border(this->pill_, pct > 0 ? kc : 0x1C242E, 1);
    set_text_colour(this->pill_text_, pct > 0 ? TEXT : MUTED);
  }
}

// ---------- scenes ----------

static uint32_t fnv1a(const std::string &s) {
  uint32_t h = 2166136261u;
  for (char c : s)
    h = (h ^ (uint8_t) c) * 16777619u;
  return h;
}
static std::string scene_key(const std::string &entity, int slot) {
  char k[16];
  snprintf(k, sizeof(k), "sc%08x%d", (unsigned) fnv1a(entity), slot);
  return k;
}
// a saved light's colour as shown: its colour or white, stronger the brighter it was
static uint32_t scene_col(const SceneLight &l) {
  if (!l.on)
    return 0x1E2632;
  if (l.mode == 3)  // a blind: its colour, stronger the further open
    return mixc(KIND_COLOUR[BLIND], HUB, 0.35f + 0.65f * std::max(0, std::min(100, l.bri)) / 100.0f);
  uint32_t c = l.mode == 2   ? mixc(hue_col(l.hue), 0xFFFFFF, std::max(0, std::min(100, l.sat)) / 100.0f)
               : l.mode == 1 ? ct_col(std::max(0.0f, std::min(1.0f, (l.ct - 2000) / 4500.0f)))
                             : 0xFFC98A;
  return mixc(c, HUB, 0.35f + 0.65f * std::max(0, std::min(100, l.bri)) / 100.0f);
}

std::vector<int> OrbitRemote::scene_lights_(int item) const {
  const Item &it = this->items_[item];
  return it.members.empty() ? std::vector<int>{item} : it.members;
}

void OrbitRemote::load_scenes_(int item) {
  if (item < 0 || this->scenes_for_ == this->items_[item].entity)
    return;
  this->scenes_for_ = this->items_[item].entity;
  this->scene_sel_ = 0;
  this->confirm_slot_ = -1;
  nvs_handle_t h;
  bool open = nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK;
  for (int s = 0; s < SCENES; s++) {
    Scene &sc = this->scenes_[s];
    sc = Scene();
    size_t len = 0;
    std::string key = scene_key(this->scenes_for_, s), text;
    if (!open || nvs_get_blob(h, key.c_str(), nullptr, &len) != ESP_OK || len == 0)
      continue;
    text.resize(len);
    if (nvs_get_blob(h, key.c_str(), text.data(), &len) != ESP_OK)
      continue;
    // "<saved>\n" then a line per light: "entity|on|bri|mode|ct|hue|sat"
    size_t pos = text.find('\n');
    if (pos == std::string::npos)
      continue;
    sc.saved = strtoul(text.c_str(), nullptr, 10);
    while (pos < text.size()) {
      size_t end = text.find('\n', pos + 1);
      if (end == std::string::npos)
        end = text.size();
      std::string line = text.substr(pos + 1, end - pos - 1);
      pos = end;
      size_t bar = line.find('|');
      if (bar == std::string::npos)
        continue;
      SceneLight l;
      int on = 0;
      l.entity = line.substr(0, bar);
      if (sscanf(line.c_str() + bar + 1, "%d|%d|%d|%d|%d|%d", &on, &l.bri, &l.mode, &l.ct, &l.hue, &l.sat) == 6) {
        l.on = on != 0;
        sc.lights.push_back(l);
      }
    }
    sc.set = !sc.lights.empty();
  }
  if (open)
    nvs_close(h);
}

void OrbitRemote::save_scene_(int item, int slot) {
  this->load_scenes_(item);
  Scene sc;
  sc.set = true;
  if (this->clock_ != nullptr && this->clock_->now().is_valid())
    sc.saved = this->clock_->now().timestamp;
  std::string text = std::to_string(sc.saved) + "\n";
  for (int j : this->scene_lights_(item)) {
    const Item &it = this->items_[j];
    SceneLight l;
    l.entity = it.entity;
    l.on = it.on;
    if (it.kind == BLIND) {
      l.mode = 3;
      l.bri = it.has_pos ? it.pos : (it.on ? 100 : 0);
      l.on = l.bri > 0;
      l.ct = it.has_tilt ? it.tilt : -1;
      l.hue = it.has_pos ? 1 : 0;
      l.sat = 0;
    } else {
      l.bri = it.dimmable ? it.bri : 100;
      bool colour = it.has_colour && (it.mode_known ? it.hs_mode : !it.has_ct);
      l.mode = colour ? 2 : it.has_ct ? 1 : 0;
      l.ct = it.ct;
      l.hue = it.hue;
      l.sat = it.sat;
    }
    char b[96];
    snprintf(b, sizeof(b), "|%d|%d|%d|%d|%d|%d\n", l.on ? 1 : 0, l.bri, l.mode, l.ct, l.hue, l.sat);
    text += l.entity + b;
    sc.lights.push_back(l);
  }
  nvs_handle_t h;
  bool ok = false;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    ok = nvs_set_blob(h, scene_key(this->items_[item].entity, slot).c_str(), text.data(), text.size()) == ESP_OK &&
         nvs_commit(h) == ESP_OK;
    nvs_close(h);
  }
  if (ok)
    this->backup_scene_(scene_key(this->items_[item].entity, slot), text);
  ESP_LOGI(TAG, "Saved scene %d of %s (%u lights)%s", slot + 1, this->items_[item].entity.c_str(),
           (unsigned) sc.lights.size(), ok ? "" : ": could not write to flash");
  this->scenes_[slot] = sc;
  this->dirty_ = true;
}

void OrbitRemote::restore_scene_(int item, int slot) {
  const Scene &sc = this->scenes_[slot];
  // scene.apply sets every light at once, without leaving a scene behind; a template, so the states arrive
  // as a mapping (spaces keep "} }" from ending the template early)
  std::string ents = "{{ {";
  char b[96];
  uint32_t until = millis() + 4000;
  for (size_t n = 0; n < sc.lights.size(); n++) {
    const SceneLight &l = sc.lights[n];
    bool blind = l.mode == 3;
    ents += (n ? ", '" : "'") + l.entity + "': { 'state': '" +
            (blind ? (l.on ? "open" : "closed") : (l.on ? "on" : "off")) + "'";
    if (blind) {
      if (l.hue) {
        snprintf(b, sizeof(b), ", 'current_position': %d", l.bri);
        ents += b;
      }
      if (l.ct >= 0) {
        snprintf(b, sizeof(b), ", 'current_tilt_position': %d", l.ct);
        ents += b;
      }
    } else if (l.on) {
      snprintf(b, sizeof(b), ", 'brightness': %d", (int) lroundf(l.bri * 2.55f));
      ents += b;
      if (l.mode == 2)
        snprintf(b, sizeof(b), ", 'hs_color': [%d, %d]", l.hue, l.sat);
      else if (l.mode == 1)
        snprintf(b, sizeof(b), ", 'color_temp_kelvin': %d", l.ct);
      else
        b[0] = 0;
      ents += b;
    }
    ents += " }";
    // show it at once
    auto f = this->by_entity_.find(l.entity);
    if (f != this->by_entity_.end())
      for (int j : f->second) {
        Item &it = this->items_[j];
        it.on = l.on;
        if (blind) {
          if (l.hue)
            it.pos = l.bri;
          if (l.ct >= 0)
            it.tilt = l.ct;
        } else if (l.on) {
          it.bri = l.bri;
          if (l.mode == 2) {
            it.hue = l.hue;
            it.sat = l.sat;
            it.hs_mode = true;
          } else if (l.mode == 1) {
            it.ct = l.ct;
            it.hs_mode = false;
          }
        }
        it.hold_until = until;
      }
  }
  ents += " } }}";
  ESP_LOGD(TAG, "scene.apply %s", ents.c_str());
  api::HomeassistantActionRequest req;
  req.service = ProgmemStringRef::from_lit("scene.apply");
  req.data.init(1);
  auto &t = req.data.emplace_back();
  t.key = ProgmemStringRef::from_lit("transition");
  t.value = ProgmemStringRef::from_lit("1");
  req.data_template.init(1);
  auto &e = req.data_template.emplace_back();
  e.key = ProgmemStringRef::from_lit("entities");
  e.value = ProgmemStringRef(StringRef(ents));
  api::global_api_server->send_homeassistant_action(req);
  // the group follows its lights; don't let its own reports flicker meanwhile
  bool any = false;
  for (auto &l : sc.lights)
    any |= l.on;
  this->items_[item].on = any;
  this->items_[item].hold_until = until;
  this->dirty_ = true;
}

// Each knob's slots are kept apart in Home Assistant's copy, under "<knob name>:<slot key>"
void OrbitRemote::backup_scene_(const std::string &key, const std::string &text) {
  if (api::global_api_server == nullptr || !api::global_api_server->is_connected())
    return;  // sent again from the flash on the next connection
  std::string id = App.get_name() + ":" + key;
  api::HomeassistantActionRequest req;
  req.service = ProgmemStringRef::from_lit("esphome.orbit_remote_scene_saved");
  req.is_event = true;
  req.data.init(2);
  auto &k = req.data.emplace_back();
  k.key = ProgmemStringRef::from_lit("key");
  k.value = ProgmemStringRef(StringRef(id));
  auto &v = req.data.emplace_back();
  v.key = ProgmemStringRef::from_lit("text");
  v.value = ProgmemStringRef(StringRef(text));
  api::global_api_server->send_homeassistant_action(req);
}

void OrbitRemote::clear_scene(const std::string &key) {
  if (key.size() > 15 || key.rfind("sc", 0) != 0)
    return;
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
    return;
  esp_err_t err = nvs_erase_key(h, key.c_str());
  if (err == ESP_OK)
    nvs_commit(h);
  nvs_close(h);
  this->backup_scene_(key, "");  // the copy keeps "" for it, so it is not brought back
  ESP_LOGI(TAG, "Cleared scene %s%s", key.c_str(), err == ESP_OK ? "" : " (it was not in flash)");
  this->scenes_for_.clear();     // read them again
  this->dirty_ = true;
}

// Home Assistant's copy (the Orbit Remote integration sends it when the knob connects): "v1|" then JSON,
// { "<key>": "<slot as in flash>", ... }. The flash is the working copy: a slot missing there (after a full
// erase) is filled from the copy; one missing or different in the copy is sent to Home Assistant again (a
// save while it was away).
void OrbitRemote::restore_scenes(const std::string &s) {
  if (s.rfind("v1|", 0) != 0)
    return;
  JsonDocument doc = json::parse_json(s.substr(3));
  JsonObject copy = doc.as<JsonObject>();
  if (copy.isNull())
    return;
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
    return;
  auto read = [&](const char *key, std::string &out) {
    size_t len = 0;
    if (nvs_get_blob(h, key, nullptr, &len) != ESP_OK || len == 0)
      return false;
    out.resize(len);
    return nvs_get_blob(h, key, out.data(), &len) == ESP_OK;
  };
  int filled = 0, resent = 0;
  std::set<std::string> in_copy;
  for (JsonPair kv : copy) {
    std::string key = kv.key().c_str();
    if (key.rfind("sc", 0) != 0)
      continue;
    const char *text = kv.value().as<const char *>();
    if (key.size() > 15 || text == nullptr)
      continue;
    in_copy.insert(key);
    std::string have;
    if (!read(key.c_str(), have)) {
      // "" is a slot cleared in the card
      if (*text && nvs_set_blob(h, key.c_str(), text, strlen(text)) == ESP_OK)
        filled++;
    } else if (have != text) {
      this->backup_scene_(key, have);
      resent++;
    }
  }
  // slots in the flash the copy does not have
  std::vector<std::string> missing;
  nvs_iterator_t it = nullptr;
  esp_err_t err = nvs_entry_find("nvs", "homering", NVS_TYPE_BLOB, &it);
  while (err == ESP_OK) {
    nvs_entry_info_t info;
    nvs_entry_info(it, &info);
    if (strncmp(info.key, "sc", 2) == 0 && !in_copy.count(info.key))
      missing.push_back(info.key);
    err = nvs_entry_next(&it);
  }
  nvs_release_iterator(it);
  for (auto &key : missing) {
    std::string have;
    if (read(key.c_str(), have)) {
      this->backup_scene_(key, have);
      resent++;
    }
  }
  if (filled)
    nvs_commit(h);
  nvs_close(h);
  if (filled || resent)
    ESP_LOGI(TAG, "Scenes: %d brought back from Home Assistant, %d sent to it", filled, resent);
  if (filled) {
    this->scenes_for_.clear();  // read them again
    this->dirty_ = true;
  }
}

void OrbitRemote::render_scene_(std::string &sub) {
  int i = this->slot_item_(this->slot_);
  this->load_scenes_(i);
  char b[48];
  // the arc: a piece per slot, striped in its lights' colours
  for (int s = 0; s < SCENES; s++) {
    const Scene &sc = this->scenes_[s];
    bool sel = s == this->scene_sel_;
    float a0 = -135 + s * 90 + 3, w = 84;
    int bands = sc.set ? std::min<int>(sc.lights.size(), 9) : 1;
    for (int k = 0; k < bands; k++) {
      uint32_t c = sc.set ? scene_col(sc.lights[k * sc.lights.size() / bands]) : (sel ? 0x2A3646 : TRACK);
      if (!sel)
        c = mixc(c, BG, 0.5f);
      this->painter_.wedge(a0 + w * k / bands, a0 + w * (k + 1) / bands, sel ? 138 : 143, sel ? 162 : 157, c);
    }
    set_text_colour(this->slot_num_[s], sel ? TEXT : 0x4A5665);
  }
  // the centre: the chosen slot, a piece per light
  const Scene &sc = this->scenes_[this->scene_sel_];
  int m = sc.set ? std::min<int>(sc.lights.size(), MAX_PREV) : 0;
  // these few are still LVGL's arcs, so they are only touched when the slot looks different
  std::vector<uint32_t> prev;
  for (int k = 0; k < m; k++)
    prev.push_back(scene_col(sc.lights[k * sc.lights.size() / m]));
  if (m == 0)
    prev.push_back(0xFFFFFFFF);
  bool prev_new = prev != this->prev_shown_;
  this->prev_shown_ = prev;
  for (int k = 0; k < MAX_PREV && prev_new; k++) {
    if (k >= std::max(m, 1)) {
      show(this->prev_[k], false);
      continue;
    }
    if (m == 0) {
      set_wedge(this->prev_[k], -180, 180, 27, 29, 0x2A3646);
      continue;
    }
    float gap = m > 1 ? 3 : 0;
    float a0 = -180 + 360.0f * k / m, a1 = -180 + 360.0f * (k + 1) / m;
    set_wedge(this->prev_[k], a0 + gap / 2, a1 - gap / 2, 16, 29, prev[k]);
  }
  if (!sc.set) {
    sub = "Empty · tap Save";
    set_text(this->adj_date_, "");
  } else {
    int on = 0, sum = 0;
    for (auto &l : sc.lights)
      if (l.on) {
        on++;
        sum += l.bri;
      }
    const SceneLight &l0 = sc.lights[0];
    if (l0.mode == 3) {
      std::string t = !l0.on ? "Closed" : (l0.hue && l0.bri < 100) ? "Open " + std::to_string(l0.bri) + " %" : "Open";
      if (l0.ct >= 0)
        t += " · slats " + std::to_string(l0.ct) + " %";
      snprintf(b, sizeof(b), "%s", t.c_str());
    } else if (sc.lights.size() > 1)
      snprintf(b, sizeof(b), on ? "%d of %u on · %d %%" : "All off", on, (unsigned) sc.lights.size(),
               on ? sum / on : 0);
    else
      snprintf(b, sizeof(b), on ? "%d %%" : "Off", on ? sum : 0);
    sub = b;
    std::string date = "Saved";
    if (sc.saved > 0)
      date = ESPTime::from_epoch_local(sc.saved).strftime("Saved %d %b");
    set_text(this->adj_date_, date.c_str());
  }
  if (this->confirm_slot_ == this->scene_sel_ && millis() < this->confirm_until_)
    sub = "Tap Save again to replace";
}

void OrbitRemote::dump_config() {
  ESP_LOGCONFIG(TAG, "  Child lock: %s (kinds %u), cooldown %s", this->lock_on_ ? "on" : "off", this->lock_kinds_,
                this->cooldown_ ? "on" : "off");
  ESP_LOGCONFIG(TAG, "Orbit Remote: %s", this->summary_.c_str());
  ESP_LOGCONFIG(TAG, "  Outside temperature: %s (%.1f)",
                this->outside_entity_.empty() ? "not set in the script" : this->outside_entity_.c_str(), this->outside_);
  for (const Room &r : this->rooms_)
    ESP_LOGCONFIG(TAG, "  Room %s: %u things", r.name.c_str(), (unsigned) r.items.size());
  for (const Item &it : this->items_)
    if (!it.members.empty())
      ESP_LOGCONFIG(TAG, "  Group %s (room %d): %u lights", it.name.c_str(), it.room, (unsigned) it.members.size());
}

}  // namespace orbit_remote
}  // namespace esphome
