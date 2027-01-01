#include "ring_painter.h"

#include <algorithm>
#include <cmath>

namespace esphome {
namespace orbit_remote {

static constexpr float PI_F = 3.14159265f;

static inline uint16_t to565(uint32_t c) {
  return ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
}
static inline uint16_t swap16(uint16_t v) { return (uint16_t) ((v << 8) | (v >> 8)); }
// a * w + b * (32 - w), all three colours at once
static inline uint16_t mix565(uint16_t a, uint16_t b, uint32_t w) {
  uint32_t x = (a | ((uint32_t) a << 16)) & 0x07E0F81F, y = (b | ((uint32_t) b << 16)) & 0x07E0F81F;
  uint32_t m = ((x * w + y * (32 - w)) >> 5) & 0x07E0F81F;
  return (uint16_t) (m | (m >> 16));
}
static inline float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

bool RingPainter::setup(void *(*alloc)(size_t)) {
  this->map_ = (uint32_t *) alloc(HALF * HALF * sizeof(uint32_t));
  this->table_ = (uint16_t *) alloc(MAX_ZONES * ANGLES * sizeof(uint16_t));
  this->runs_ = (uint8_t *) alloc(MAX_ZONES * ANGLES);
  if (this->map_ == nullptr || this->table_ == nullptr || this->runs_ == nullptr)
    return false;
  // the quarter from 12 to 3 o'clock; the others are its mirror images
  for (int y = 0; y < HALF; y++) {
    for (int x = 0; x < HALF; x++) {
      float dx = x + 0.5f, dy = HALF - y - 0.5f;
      int a = std::min(ANGLES / 4 - 1, (int) (atan2f(dx, dy) * (ANGLES / 2) / PI_F));
      int r = std::min(RADII - 1, (int) lroundf(sqrtf(dx * dx + dy * dy) * 8));
      this->map_[y * HALF + x] = (uint32_t) r << 16 | a;
    }
  }
  this->begin(0);
  this->build_();
  return true;
}

void RingPainter::begin(uint32_t background) {
  this->bg_ = background;
  this->shapes_.clear();
}
void RingPainter::wedge(float a0, float a1, int r0, int r1, uint32_t colour) {
  if (a1 > a0 && r1 > r0)
    this->shapes_.push_back({a0, a1, (float) r0, (float) r1, colour, 0});
}
void RingPainter::disc(float x, float y, float r, uint32_t colour) {
  this->shapes_.push_back({x, y, 0, r, colour, 1});
}
void RingPainter::mark(float angle, float half_width, int r0, int r1, uint32_t colour) {
  this->shapes_.push_back({angle - half_width, angle + half_width, (float) r0, (float) r1, colour, 2});
}

void RingPainter::stencil(const Stencil *s, int x, int y, uint32_t colour, uint8_t opacity) {
  if (s != nullptr && s->w > 0)
    this->shapes_.push_back({(float) x, (float) y, (float) opacity, 0, colour, 3, s});
}

// ---------- what changed ----------

RingPainter::Box RingPainter::sector_box_(float a0, float a1, float r0, float r1) {
  if (a1 < a0)
    std::swap(a0, a1);
  if (a1 - a0 >= 359)
    return {(int) floorf(HALF - r1) - 1, (int) floorf(HALF - r1) - 1, (int) ceilf(HALF + r1) + 1,
            (int) ceilf(HALF + r1) + 1};
  float x1 = SIZE, y1 = SIZE, x2 = 0, y2 = 0;
  auto add = [&](float a, float r) {
    float s = a * PI_F / 180, x = HALF + r * sinf(s), y = HALF - r * cosf(s);
    x1 = std::min(x1, x);
    x2 = std::max(x2, x);
    y1 = std::min(y1, y);
    y2 = std::max(y2, y);
  };
  // half a degree more on both sides: the edges are smoothed
  a0 -= 0.5f;
  a1 += 0.5f;
  for (float a : {a0, a1}) {
    add(a, r0);
    add(a, r1);
  }
  for (float a = ceilf(a0 / 90) * 90; a <= a1; a += 90)  // where the arc reaches furthest out
    add(a, r1);
  return {(int) floorf(x1) - 1, (int) floorf(y1) - 1, (int) ceilf(x2) + 1, (int) ceilf(y2) + 1};
}
RingPainter::Box RingPainter::shape_box_(const Shape &s) {
  if (s.kind == 3) {
    int x = (int) s.a0 + s.stencil->x, y = (int) s.a1 + s.stencil->y;
    return {x, y, x + s.stencil->w - 1, y + s.stencil->h - 1};
  }
  if (s.kind != 1)
    return sector_box_(s.a0, s.a1, s.r0, s.r1);
  return {(int) floorf(s.a0 - s.r1) - 1, (int) floorf(s.a1 - s.r1) - 1, (int) ceilf(s.a0 + s.r1) + 1,
          (int) ceilf(s.a1 + s.r1) + 1};
}

int RingPainter::commit(Box out[MAX_BOXES]) {
  if (this->shapes_ == this->shown_ && this->bg_ == this->shown_bg_)
    return 0;
  int n = 0;
  bool all = this->shapes_.size() != this->shown_.size() || this->bg_ != this->shown_bg_;
  auto add = [&](Box b) {
    b = {std::max(b.x1, 0), std::max(b.y1, 0), std::min(b.x2, SIZE - 1), std::min(b.y2, SIZE - 1)};
    if (b.x1 > b.x2 || b.y1 > b.y2 || all)
      return;
    for (int i = 0; i < n; i++) {
      Box &o = out[i];
      if (b.x1 > o.x2 + 8 || b.x2 < o.x1 - 8 || b.y1 > o.y2 + 8 || b.y2 < o.y1 - 8)
        continue;
      o = {std::min(o.x1, b.x1), std::min(o.y1, b.y1), std::max(o.x2, b.x2), std::max(o.y2, b.y2)};
      return;
    }
    if (n < MAX_BOXES)
      out[n++] = b;
    else
      all = true;
  };
  for (size_t i = 0; i < this->shapes_.size() && !all; i++) {
    const Shape &a = this->shapes_[i], &b = this->shown_[i];
    if (a == b)
      continue;
    if (a.kind != b.kind) {
      all = true;
    } else if (a.kind == 0 && a.colour == b.colour && a.r0 == b.r0 && a.r1 == b.r1 &&
               std::fabs(a.a0 - b.a0) < 180 && std::fabs(a.a1 - b.a1) < 180) {
      // the same arc, longer or shorter: only the part between
      if (a.a0 != b.a0)
        add(sector_box_(a.a0, b.a0, a.r0, a.r1));
      if (a.a1 != b.a1)
        add(sector_box_(a.a1, b.a1, a.r0, a.r1));
    } else {
      add(shape_box_(a));
      add(shape_box_(b));
    }
  }
  int area = 0;
  for (int i = 0; i < n; i++)
    area += (out[i].x2 - out[i].x1 + 1) * (out[i].y2 - out[i].y1 + 1);
  if (all || area > SIZE * SIZE * 2 / 3) {
    out[0] = {0, 0, SIZE - 1, SIZE - 1};
    n = 1;
  }
  this->shown_ = this->shapes_;
  this->shown_bg_ = this->bg_;
  this->build_();
  return n;
}

// ---------- the tables ----------

void RingPainter::build_radii_() {
  int z = 0;
  for (int i = 0; i < RADII; i++) {
    float r = i / 8.0f;
    while (z < this->bounds_n_ && r >= this->bounds_[z] + 0.5f)
      z++;
    // within half a pixel of the next zone: some of both
    float next = z < this->bounds_n_ ? clamp01(r - this->bounds_[z] + 0.5f) : 0;
    this->radii_[i] = {(uint8_t) z, (uint8_t) lroundf(next * 32)};
  }
}

void RingPainter::build_() {
  int b[MAX_ZONES - 1], n = 0;
  auto bound = [&](int r) {
    if (r <= 0 || n >= MAX_ZONES - 1)
      return;
    int *at = std::lower_bound(b, b + n, r);
    if (at != b + n && *at == r)
      return;
    std::copy_backward(at, b + n, b + n + 1);
    *at = r;
    n++;
  };
  for (const Shape &s : this->shown_) {
    if (s.kind == 0) {
      bound((int) s.r0);
      bound((int) s.r1);
    }
  }
  if (n != this->bounds_n_ || !std::equal(b, b + n, this->bounds_)) {
    std::copy(b, b + n, this->bounds_);
    this->bounds_n_ = n;
    this->build_radii_();
  }
  uint16_t bg = to565(this->shown_bg_);
  for (int z = 0; z <= n; z++) {
    float in = z == 0 ? 0 : b[z - 1], out = z == n ? 1000 : b[z];
    this->plain_[z] = bg;
    this->zone_[z] = &this->plain_[z];
    this->zone_mask_[z] = 0;
    this->zone_run_[z] = &this->plain_run_;
    uint16_t *row = this->table_ + z * ANGLES;
    float soft = ANGLES / (2 * PI_F) / std::max(20.0f, (in + std::min(out, 180.0f)) / 2);  // entries per pixel
    for (const Shape &s : this->shown_) {
      if (s.kind != 0 || s.r0 > in || s.r1 < out)
        continue;
      uint16_t col = to565(s.colour);
      if (s.a1 - s.a0 >= 359.5f) {
        this->plain_[z] = col;
        this->zone_[z] = &this->plain_[z];
        this->zone_mask_[z] = 0;
        continue;
      }
      if (this->zone_mask_[z] == 0) {
        std::fill(row, row + ANGLES, this->plain_[z]);
        this->zone_[z] = row;
        this->zone_mask_[z] = ANGLES - 1;
      }
      float e0 = s.a0 * ANGLES / 360, e1 = s.a1 * ANGLES / 360;
      int k0 = (int) floorf(e0 - soft), k1 = (int) ceilf(e1 + soft);
      int f0 = (int) ceilf(e0 + soft / 2), f1 = (int) floorf(e1 - soft / 2) - 1;  // fully covered
      for (int k = k0; k <= k1; k++) {
        if (k == f0 && f1 > f0) {
          for (; k <= f1; k++)
            row[k & (ANGLES - 1)] = col;
        }
        float m = k + 0.5f;
        float cover = std::min(clamp01((m - e0) / soft + 0.5f), clamp01((e1 - m) / soft + 0.5f));
        int w = lroundf(cover * 32);
        if (w > 0)
          row[k & (ANGLES - 1)] = mix565(col, row[k & (ANGLES - 1)], w);
      }
    }
    if (this->zone_mask_[z] != 0) {
      uint8_t *run = this->runs_ + z * ANGLES, id = 0;
      uint16_t last = row[0];
      for (int k = 0; k < ANGLES; k++) {
        if (row[k] != last) {
          last = row[k];
          id++;  // starting over at 256 does no harm: eight pixels never reach that far
        }
        run[k] = id;
      }
      this->zone_run_[z] = run;
    }
  }
}

// ---------- the pixels ----------

// A stretch of one half of a row. Angle and distance only grow or only shrink along it, so if a few pixels begin
// and end in the same zone and in the same colour, all between are that colour too: eight are tried, then four.
template<int DIR, bool SWAP>
void RingPainter::fill_(uint16_t *dst, int n, const uint32_t *map, int angle0, int sign) const {
  const Radius *radii = this->radii_;
  auto angle = [&](uint32_t m) -> uint32_t { return angle0 + sign * (int) (m & 0xFFFF); };
  auto plain = [&](int count) -> bool {
    uint32_t m0 = map[0], m1 = map[(count - 1) * DIR];
    Radius r0 = radii[m0 >> 16], r1 = radii[m1 >> 16];
    if (r0.zone != r1.zone || (r0.next | r1.next) != 0)
      return false;
    uint32_t mask = this->zone_mask_[r0.zone], a0 = angle(m0) & mask, a1 = angle(m1) & mask;
    const uint8_t *run = this->zone_run_[r0.zone];
    if (run[a0] != run[a1])
      return false;
    uint16_t c = this->zone_[r0.zone][a0];
    if (SWAP)
      c = swap16(c);
    for (int i = 0; i < count; i += 4) {
      dst[i] = c;
      dst[i + 1] = c;
      dst[i + 2] = c;
      dst[i + 3] = c;
    }
    dst += count;
    map += count * DIR;
    n -= count;
    return true;
  };
  auto pixels = [&](int count) {
    n -= count;
    for (; count > 0; count--, map += DIR) {
      uint32_t m = *map, a = angle(m);
      Radius r = radii[m >> 16];
      uint16_t c = this->zone_[r.zone][a & this->zone_mask_[r.zone]];
      if (r.next != 0)
        c = mix565(this->zone_[r.zone + 1][a & this->zone_mask_[r.zone + 1]], c, r.next);
      *dst++ = SWAP ? swap16(c) : c;
    }
  };
  while (n >= 8) {
    if (plain(8))
      continue;
    for (int half = 0; half < 2; half++)
      if (!plain(4))
        pixels(4);
  }
  if (n >= 4 && !plain(4))
    pixels(4);
  pixels(n);
}

void RingPainter::draw(uint16_t *dst, int stride, int x1, int y1, int x2, int y2, bool swapped) const {
  const uint16_t bg = swapped ? swap16(to565(this->shown_bg_)) : to565(this->shown_bg_);
  for (int y = y1; y <= y2; y++, dst += stride) {
    if (y < 0 || y >= SIZE)
      continue;
    const bool top = y < HALF;
    const uint32_t *row = this->map_ + (top ? y : SIZE - 1 - y) * HALF;
    // the glass is round: nothing to work out in the corners
    float dy = top ? HALF - y - 0.5f : y - HALF + 0.5f;
    int reach = std::min(HALF, (int) sqrtf(std::max(0.0f, 181.0f * 181.0f - dy * dy)) + 1);
    int in1 = std::max(x1, HALF - reach), in2 = std::min(x2, HALF + reach - 1);
    int x = x1;
    for (; x <= x2 && x < in1; x++)
      dst[x - x1] = bg;
    // the left half runs towards the middle, so its quarter of the map is read backwards
    int left = std::min(in2, HALF - 1);
    if (x <= left) {
      if (swapped)
        this->fill_<-1, true>(dst + (x - x1), left - x + 1, row + (HALF - 1 - x),
                              top ? ANGLES - 1 : ANGLES / 2, top ? -1 : 1);
      else
        this->fill_<-1, false>(dst + (x - x1), left - x + 1, row + (HALF - 1 - x),
                               top ? ANGLES - 1 : ANGLES / 2, top ? -1 : 1);
      x = left + 1;
    }
    if (x <= in2) {
      if (swapped)
        this->fill_<1, true>(dst + (x - x1), in2 - x + 1, row + (x - HALF), top ? 0 : ANGLES / 2 - 1, top ? 1 : -1);
      else
        this->fill_<1, false>(dst + (x - x1), in2 - x + 1, row + (x - HALF), top ? 0 : ANGLES / 2 - 1, top ? 1 : -1);
      x = in2 + 1;
    }
    for (; x <= x2; x++)
      dst[x - x1] = bg;
  }
  dst -= (ptrdiff_t) stride * (y2 - y1 + 1);
  for (const Shape &s : this->shown_)
    if (s.kind != 0)
      this->draw_shape_(s, dst, stride, {x1, y1, x2, y2}, swapped);
}

void RingPainter::draw_shape_(const Shape &s, uint16_t *dst, int stride, const Box &b, bool swapped) const {
  Box in = shape_box_(s);
  in = {std::max(in.x1, b.x1), std::max(in.y1, b.y1), std::min(in.x2, b.x2), std::min(in.y2, b.y2)};
  if (in.x1 > in.x2 || in.y1 > in.y2)
    return;
  uint16_t col = to565(s.colour);
  if (s.kind == 3) {
    const Stencil &t = *s.stencil;
    const int tx = (int) s.a0 + t.x, ty = (int) s.a1 + t.y, opacity = (int) s.r0;
    for (int y = in.y1; y <= in.y2; y++) {
      uint16_t *row = dst + (ptrdiff_t) (y - b.y1) * stride - b.x1;
      const uint8_t *cover = t.cover + (y - ty) * t.w - tx;
      for (int x = in.x1; x <= in.x2; x++) {
        int w = cover[x];
        if (w == 0)
          continue;
        w = (w * opacity) >> 5;
        uint16_t c = mix565(col, swapped ? swap16(row[x]) : row[x], w);
        row[x] = swapped ? swap16(c) : c;
      }
    }
    return;
  }
  float inner = s.r1 > 0.5f ? (s.r1 - 0.5f) * (s.r1 - 0.5f) : 0, outer = (s.r1 + 0.5f) * (s.r1 + 0.5f);
  float mid = (s.a0 + s.a1) / 2 * PI_F / 180, half = (s.a1 - s.a0) / 2 * PI_F / 180;
  float sn = sinf(mid), cs = cosf(mid);
  for (int y = in.y1; y <= in.y2; y++) {
    uint16_t *row = dst + (ptrdiff_t) (y - b.y1) * stride - b.x1;
    for (int x = in.x1; x <= in.x2; x++) {
      float cover;
      if (s.kind == 1) {
        float dx = x + 0.5f - s.a0, dy = y + 0.5f - s.a1, d2 = dx * dx + dy * dy;
        if (d2 >= outer)
          continue;
        cover = d2 <= inner ? 1 : s.r1 + 0.5f - sqrtf(d2);
      } else {
        // along the mark's own direction, and across it
        float dx = x + 0.5f - HALF, dy = HALF - y - 0.5f;
        float r = dx * sn + dy * cs, t = std::fabs(dx * cs - dy * sn);
        cover = clamp01(r * half - t + 0.5f) * clamp01(r - s.r0 + 0.5f) * clamp01(s.r1 - r + 0.5f);
      }
      int w = (int) (cover * 32 + 0.5f);
      if (w <= 0)
        continue;
      uint16_t c = w >= 32 ? col : mix565(col, swapped ? swap16(row[x]) : row[x], w);
      row[x] = swapped ? swap16(c) : c;
    }
  }
}

}  // namespace orbit_remote
}  // namespace esphome
