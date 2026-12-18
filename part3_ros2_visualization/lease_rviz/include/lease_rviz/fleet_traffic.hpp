#pragma once

// 定義共用的機器人移動間距檢查與讓路位置搜尋。
#include "lease_rviz/fleet_map.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace lease_rviz {

// 將機器人位置投影到移動線段，檢查整段路徑是否維持最小安全距離。
inline bool segment_clear_of_robot(Point start, Point end, Point other) {
  const double dx = end.x - start.x;
  const double dy = end.y - start.y;
  const double length_squared = dx * dx + dy * dy;
  const double fraction = length_squared == 0.0 ? 0.0 : std::clamp(
      ((other.x - start.x) * dx + (other.y - start.y) * dy) /
          length_squared, 0.0, 1.0);
  return std::hypot(start.x + fraction * dx - other.x,
                    start.y + fraction * dy - other.y) >=
         kRobotMinSeparation - 1e-9;
}

inline bool segment_clear_of_robots(Point start, Point end,
                                    const std::vector<Point> &robots) {
  for (const Point other : robots) {
    if (!segment_clear_of_robot(start, end, other)) return false;
  }
  return true;
}

// 依固定方向與距離順序搜尋候選位置，並驗證範圍、地圖可通行性及其他機器人間距。
inline bool find_yield_target(Point start, Point waypoint, uint32_t robot_id,
                              const std::vector<Point> &robots, Point &target,
                              const Rectangle *bounds = nullptr) {
  const double dx = waypoint.x - start.x;
  const double dy = waypoint.y - start.y;
  const double length = std::hypot(dx, dy);
  if (length < 1e-6) return false;
  const double forward_x = dx / length;
  const double forward_y = dy / length;
  const double side = robot_id % 2 == 0 ? 1.0 : -1.0;
  const std::array<Point, 5> directions{{
      {-side * forward_y, side * forward_x},
      {side * forward_y, -side * forward_x},
      {-forward_x, -forward_y},
      {-forward_x - side * forward_y, -forward_y + side * forward_x},
      {-forward_x + side * forward_y, -forward_y - side * forward_x},
  }};
  for (const Point direction : directions) {
    for (double distance : {0.9, 0.65, 1.2}) {
      const double direction_length = std::hypot(direction.x, direction.y);
      const Point candidate{start.x + distance * direction.x / direction_length,
                            start.y + distance * direction.y / direction_length};
      if (bounds &&
          (candidate.x < bounds->min_x || candidate.x > bounds->max_x ||
           candidate.y < bounds->min_y || candidate.y > bounds->max_y)) {
        continue;
      }
      if (cell_is_walkable(cell_x(candidate.x), cell_y(candidate.y)) &&
          is_segment_walkable(start, candidate) &&
          is_segment_walkable(candidate, waypoint) &&
          segment_clear_of_robots(start, candidate, robots)) {
        target = candidate;
        return true;
      }
    }
  }
  return false;
}

}  // namespace lease_rviz
