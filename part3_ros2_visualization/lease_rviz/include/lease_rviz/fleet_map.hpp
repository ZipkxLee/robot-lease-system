#pragma once

// 共用餐廳地圖幾何、服務區配置與路徑可通行判定，供模擬器、視覺化及測試使用。
#include "lease/protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>

namespace lease_rviz {

struct Point {
  double x;
  double y;
};

struct Rectangle {
  double min_x;
  double min_y;
  double max_x;
  double max_y;
};

// 地圖與資源配置常數；服務區邊界同時用於限制機器人與資源的歸屬範圍。
inline constexpr int kChargerCount = LS_CHARGER_COUNT;
inline constexpr int kCorridorCount = LS_CORRIDOR_COUNT;
inline constexpr double kMapMinX = -30.0;
inline constexpr double kMapMaxX = 30.0;
inline constexpr double kMapMinY = -10.0;
inline constexpr double kMapMaxY = 10.0;
inline constexpr double kGridResolution = 0.25;
inline constexpr int kGridWidth =
    static_cast<int>((kMapMaxX - kMapMinX) / kGridResolution);
inline constexpr int kGridHeight =
    static_cast<int>((kMapMaxY - kMapMinY) / kGridResolution);
inline constexpr double kRobotClearance = 0.30;
inline constexpr double kRobotMinSeparation = 0.60;
inline constexpr double kCorridorHalfLength = 2.0;
inline constexpr double kCorridorLaneOffset = 0.35;
inline constexpr double kCorridorWidth = 1.50;
inline constexpr std::size_t kServiceZoneCount = 10;
inline constexpr std::array<double, kServiceZoneCount + 1> kServiceZoneEdges{{
    -30.0, -23.0, -17.0, -11.0, -5.0, 1.0,
    7.0, 13.0, 19.0, 25.0, 30.0,
}};

// 將服務區邊界內縮機器人淨空距離，並提供機器人序號和充電器索引的對應。
inline constexpr Rectangle service_zone(std::size_t zone) {
  return {kServiceZoneEdges[zone] + kRobotClearance,
          kMapMinY + kRobotClearance,
          kServiceZoneEdges[zone + 1] - kRobotClearance,
          kMapMaxY - kRobotClearance};
}

inline constexpr bool contains(Rectangle bounds, Point point) {
  return point.x >= bounds.min_x && point.x <= bounds.max_x &&
         point.y >= bounds.min_y && point.y <= bounds.max_y;
}

inline constexpr std::size_t service_zone_for_robot(std::size_t ordinal) {
  return ordinal % kServiceZoneCount;
}

inline constexpr std::size_t service_charger(std::size_t zone,
                                              std::size_t side) {
  return zone + side * kServiceZoneCount;
}

inline constexpr auto kChargers = [] {
  std::array<Point, kChargerCount> chargers{};
  constexpr int per_side = kChargerCount / 2;
  for (int i = 0; i < kChargerCount; ++i) {
    chargers[i] = {-27.0 + 6.0 * (i % per_side), i < per_side ? -9.2 : 9.2};
  }
  return chargers;
}();

inline constexpr auto kCorridors = [] {
  std::array<Point, kCorridorCount> corridors{};
  for (int i = 0; i < kCorridorCount; ++i) {
    corridors[i] = {-28.0 + 4.0 * i, 0.0};
  }
  return corridors;
}();

inline constexpr std::array<Rectangle, 2> kObstacles{{
    {-29.6, -2.8, -29.2, -1.2},
    {29.2, 1.2, 29.6, 2.8},
}};

inline constexpr auto kDiningTableCenters = [] {
  std::array<Point, (kCorridorCount - 1) * 4> tables{};
  for (int row = 0; row < 4; ++row) {
    for (int column = 0; column < kCorridorCount - 1; ++column) {
      tables[row * (kCorridorCount - 1) + column] =
          {-26.0 + 4.0 * column, -6.0 + 4.0 * row};
    }
  }
  return tables;
}();

// 桌位配送、餐椅和充電等待區的幾何工具。
inline constexpr double kTableHalfWidth = 0.50;
inline constexpr double kTableHalfHeight = 0.40;
inline constexpr double kChairRadius = 0.22;
inline constexpr double kDeliveryOffset = 1.5;

inline constexpr Point delivery_point(Point table, bool upper_side) {
  return {table.x, table.y + (upper_side ? kDeliveryOffset : -kDeliveryOffset)};
}

inline constexpr Rectangle dining_table(Point center) {
  return {center.x - kTableHalfWidth, center.y - kTableHalfHeight,
          center.x + kTableHalfWidth, center.y + kTableHalfHeight};
}

inline Point dining_chair(std::size_t table_index, std::size_t chair_index) {
  const Point center = kDiningTableCenters[table_index];
  switch (chair_index) {
    case 0: return {center.x - 0.72, center.y};
    case 1: return {center.x + 0.72, center.y};
    case 2: return {center.x, center.y - 0.56};
    default: return {center.x, center.y + 0.56};
  }
}

inline constexpr double kChargingWaitingMinRadius = 0.70;
inline constexpr double kChargingWaitingMaxRadius = 1.40;

inline bool is_in_charging_waiting_zone(std::size_t charger_index,
                                        double x, double y) {
  if (charger_index >= kChargers.size()) return false;
  const Point charger = kChargers[charger_index];
  const double dx = x - charger.x;
  const double dy = y - charger.y;
  const double distance_squared = dx * dx + dy * dy;
  return distance_squared >= kChargingWaitingMinRadius * kChargingWaitingMinRadius &&
         distance_squared <= kChargingWaitingMaxRadius * kChargingWaitingMaxRadius;
}

inline bool is_in_charging_waiting_zone(double x, double y) {
  for (std::size_t i = 0; i < kChargers.size(); ++i) {
    if (is_in_charging_waiting_zone(i, x, y)) return true;
  }
  return false;
}

inline bool segment_intersects_rectangle(Point start, Point end,
                                         Rectangle rectangle, double padding) {
  double first = 0.0;
  double last = 1.0;
  const auto clip = [&](double origin, double delta, double min, double max) {
    if (delta == 0.0) return origin >= min && origin <= max;
    double enter = (min - origin) / delta;
    double exit = (max - origin) / delta;
    if (enter > exit) std::swap(enter, exit);
    first = std::max(first, enter);
    last = std::min(last, exit);
    return first <= last;
  };
  return clip(start.x, end.x - start.x, rectangle.min_x - padding,
              rectangle.max_x + padding) &&
         clip(start.y, end.y - start.y, rectangle.min_y - padding,
              rectangle.max_y + padding);
}

// 對整段移動路徑檢查地圖邊界、障礙物、桌子和椅子，避免只檢查終點造成穿越。
inline bool is_segment_walkable(Point start, Point end, double extra = 0.0) {
  const double clearance = kRobotClearance + extra;
  for (const Point point : {start, end}) {
    if (point.x < kMapMinX + clearance || point.x > kMapMaxX - clearance ||
        point.y < kMapMinY + clearance || point.y > kMapMaxY - clearance) {
      return false;
    }
  }
  for (const Rectangle &obstacle : kObstacles) {
    if (segment_intersects_rectangle(start, end, obstacle, clearance)) {
      return false;
    }
  }
  for (const Point &center : kDiningTableCenters) {
    if (segment_intersects_rectangle(start, end, dining_table(center),
                                     clearance)) {
      return false;
    }
  }
  const double chair_clearance = clearance + kChairRadius;
  const double dx = end.x - start.x;
  const double dy = end.y - start.y;
  const double length_squared = dx * dx + dy * dy;
  for (std::size_t table = 0; table < kDiningTableCenters.size(); ++table) {
    for (std::size_t chair = 0; chair < 4; ++chair) {
      const Point point = dining_chair(table, chair);
      const double fraction = length_squared == 0.0 ? 0.0 : std::clamp(
          ((point.x - start.x) * dx + (point.y - start.y) * dy) /
              length_squared, 0.0, 1.0);
      const double offset_x = start.x + fraction * dx - point.x;
      const double offset_y = start.y + fraction * dy - point.y;
      if (offset_x * offset_x + offset_y * offset_y <=
          chair_clearance * chair_clearance) {
        return false;
      }
    }
  }
  return true;
}

inline bool is_walkable(double x, double y) {
  return is_segment_walkable({x, y}, {x, y});
}

inline Point cell_center(int cell_x, int cell_y) {
  return {kMapMinX + (static_cast<double>(cell_x) + 0.5) * kGridResolution,
          kMapMinY + (static_cast<double>(cell_y) + 0.5) * kGridResolution};
}

inline int cell_x(double x) {
  return static_cast<int>((x - kMapMinX) / kGridResolution);
}

inline int cell_y(double y) {
  return static_cast<int>((y - kMapMinY) / kGridResolution);
}

// 網格中的可行走判斷會將半格對角線納入淨空，確保整個網格格子都安全。
inline bool cell_is_walkable(int x, int y) {
  if (x < 0 || x >= kGridWidth || y < 0 || y >= kGridHeight) return false;
  const Point center = cell_center(x, y);
  // A free cell must be safe over its full area, not only at its center.
  constexpr double half_diagonal = kGridResolution * 0.7071067811865476;
  return is_segment_walkable(center, center, half_diagonal);
}

}  // namespace lease_rviz
