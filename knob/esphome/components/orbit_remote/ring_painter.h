#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace esphome {
namespace orbit_remote {

// Draws everything round on the screen in one pass: the slices, the arcs, the hub and the small dots.
//
// LVGL draws each arc by itself, about 2 ms apiece whatever its size, and a ring has 20-30. Here every pixel's
// angle and distance from the centre are worked out once at start-up. A frame then only fills a small table,
// which colour each angle has in each ring-shaped zone, and looks every pixel up in it.
//
// Angles are in degrees, 0 at 12 o'clock, clockwise. No ESP or LVGL code in here, so it also runs on a computer.
class RingPainter {
 public:
  static constexpr int SIZE = 360;
  struct Box {
    int x1, y1, x2, y2;  // inclusive
  };
  static constexpr int MAX_BOXES = 8;

  /// Memory for the tables, about 330 kB; `alloc` as malloc. False if there is none.
  bool setup(void *(*alloc)(size_t));

  // ----- a frame's shapes, later ones on top -----
  void begin(uint32_t background);
  void wedge(float a0, float a1, int r0, int r1, uint32_t colour);
  void ring(int r0, int r1, uint32_t colour) { this->wedge(0, 360, r0, r1, colour); }
  // these lie above all wedges, in their order
  void disc(float x, float y, float r, uint32_t colour);
  void mark(float angle, float half_width, int r0, int r1, uint32_t colour);  // a thin wedge across an arc
  // A text or an icon, already drawn: how much of its colour each pixel gets, 0-32, row by row.
  struct Stencil {
    int x, y, w, h;  // its place, from the point it is put at
    uint8_t *cover;
  };
  void stencil(const Stencil *s, int x, int y, uint32_t colour, uint8_t opacity = 32);  // opacity 0-32
  /// Call before freeing stencils: everything is taken as new next time.
  void forget() { this->shown_.clear(); }
  /// Takes the shapes over. Returns the number of boxes that look different now (0: nothing changed).
  int commit(Box out[MAX_BOXES]);

  /// Fills x1..x2, y1..y2 (inclusive) of the picture; `dst` is that box's first pixel, `stride` in pixels.
  void draw(uint16_t *dst, int stride, int x1, int y1, int x2, int y2, bool swapped) const;

 protected:
  static constexpr int HALF = SIZE / 2;
  static constexpr int ANGLES = 4096;     // table entries for a full turn
  static constexpr int RADII = 2048;      // in 1/8 pixel
  static constexpr int MAX_ZONES = 16;    // rings between two neighbouring radii

  struct Shape {
    float a0, a1;  // a wedge or mark: from and to; a disc: x and y
    float r0, r1;  // a disc: r1 is its radius
    uint32_t colour;
    uint8_t kind;  // 0 wedge, 1 disc, 2 mark, 3 stencil (at a0, a1; r0 its opacity)
    const Stencil *stencil{nullptr};
    bool operator==(const Shape &o) const {
      return a0 == o.a0 && a1 == o.a1 && r0 == o.r0 && r1 == o.r1 && colour == o.colour && kind == o.kind &&
             stencil == o.stencil;
    }
  };
  struct Radius {
    uint8_t zone;
    uint8_t next;  // how much of the next zone out is in it, 0-32: smooths the round edges
  };

  void build_();
  void build_radii_();
  template<int DIR, bool SWAP> void fill_(uint16_t *dst, int n, const uint32_t *map, int angle0, int sign) const;
  void draw_shape_(const Shape &s, uint16_t *dst, int stride, const Box &b, bool swapped) const;
  static Box sector_box_(float a0, float a1, float r0, float r1);
  static Box shape_box_(const Shape &s);

  uint32_t *map_{nullptr};     // a quarter of the screen: angle (10 bits) and distance in 1/8 pixel
  uint16_t *table_{nullptr};   // ANGLES colours per zone
  Radius radii_[RADII];
  int bounds_[MAX_ZONES - 1];  // the radii between the zones
  int bounds_n_{-1};
  const uint16_t *zone_[MAX_ZONES];  // the zone's row in table_, or its only colour
  uint16_t zone_mask_[MAX_ZONES];
  uint16_t plain_[MAX_ZONES];
  uint8_t *runs_{nullptr};           // beside table_: neighbouring angles of the same colour have the same number
  const uint8_t *zone_run_[MAX_ZONES];
  uint8_t plain_run_{0};
  uint32_t bg_{0}, shown_bg_{0};
  std::vector<Shape> shapes_, shown_;
};

}  // namespace orbit_remote
}  // namespace esphome
