#include "lease_rviz/fleet_map.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <queue>

int main() {
  using namespace lease_rviz;
  if (kCorridors.size() != 15 || kChargers.size() != 20 ||
      kDiningTableCenters.size() != 56 ||
      kMapMaxX - kMapMinX != 60.0 || kMapMaxY - kMapMinY != 20.0) {
    std::cerr << "unexpected corridor or charger count\n";
    return 1;
  }
  for (std::size_t i = 0; i < kCorridors.size(); ++i) {
    const Point corridor = kCorridors[i];
    if (i > 0) {
      if (corridor.x - kCorridors[i - 1].x != 4.0) {
        std::cerr << "corridors must be evenly spaced\n";
        return 1;
      }
      int table_count = 0;
      for (const Point table : kDiningTableCenters) {
        if (table.x > kCorridors[i - 1].x && table.x < corridor.x) {
          if (table.x != (kCorridors[i - 1].x + corridor.x) / 2.0) {
            std::cerr << "table is not centered between corridors\n";
            return 1;
          }
          ++table_count;
        }
      }
      if (table_count != 4) {
        std::cerr << "expected four tables between adjacent corridors\n";
        return 1;
      }
    }
    for (double y = -9.0; y <= 9.0; y += 0.25) {
      for (double offset : {-kCorridorWidth / 2.0, 0.0, kCorridorWidth / 2.0}) {
        if (!is_walkable(corridor.x + offset, y)) {
          std::cerr << "blocked vertical corridor " << i << '\n';
          return 1;
        }
      }
    }
  }

  std::array<bool, kGridWidth * kGridHeight> visited{};
  std::queue<std::array<int, 2>> pending;
  const auto enqueue = [&](int x, int y) {
    if (!cell_is_walkable(x, y)) return;
    const int index = y * kGridWidth + x;
    if (visited[index]) return;
    visited[index] = true;
    pending.push({x, y});
  };
  enqueue(cell_x(0.0), cell_y(0.0));
  while (!pending.empty()) {
    const auto current = pending.front();
    pending.pop();
    enqueue(current[0] - 1, current[1]);
    enqueue(current[0] + 1, current[1]);
    enqueue(current[0], current[1] - 1);
    enqueue(current[0], current[1] + 1);
  }
  const auto reachable = [&](Point point) {
    const int x = cell_x(point.x);
    const int y = cell_y(point.y);
    return cell_is_walkable(x, y) && visited[y * kGridWidth + x];
  };
  for (const Point corridor : kCorridors) {
    for (double direction : {-1.0, 1.0}) {
      const Point entry{corridor.x + direction * kCorridorLaneOffset,
                        corridor.y + direction * kCorridorHalfLength};
      const Point exit{entry.x, corridor.y - direction * kCorridorHalfLength};
      if (!reachable(entry) || !reachable(exit) ||
          !is_segment_walkable(entry, exit)) {
        std::cerr << "unreachable or blocked corridor lane\n";
        return 1;
      }
      std::array<Point, LS_CORRIDOR_CAPACITY> positions{};
      for (std::size_t i = 0; i < positions.size(); ++i) {
        const Point robot{corridor.x + kCorridorLaneOffset,
                          corridor.y - 1.5 + static_cast<double>(i) * 0.75};
        const Point opposing{corridor.x - kCorridorLaneOffset, robot.y};
        if (!is_walkable(robot.x, robot.y) ||
            !is_walkable(opposing.x, opposing.y) ||
            std::abs(robot.y - corridor.y) > kCorridorHalfLength ||
            std::hypot(robot.x - opposing.x, robot.y - opposing.y) <
                kRobotMinSeparation) {
          std::cerr << "corridor cannot accommodate five separated robots\n";
          return 1;
        }
        for (std::size_t j = 0; j < i; ++j) {
          if (std::hypot(robot.x - positions[j].x, robot.y - positions[j].y) <
              kRobotMinSeparation) {
            std::cerr << "corridor robots are too close\n";
            return 1;
          }
        }
        positions[i] = robot;
      }
    }
  }
  int lower_chargers = 0;
  int upper_chargers = 0;
  for (const Point charger : kChargers) {
    if (!reachable(charger)) {
      std::cerr << "unreachable charger\n";
      return 1;
    }
    lower_chargers += charger.y < -6.0;
    upper_chargers += charger.y > 6.0;
  }
  if (lower_chargers != 10 || upper_chargers != 10) {
    std::cerr << "chargers must be distributed at both ends of the seating\n";
    return 1;
  }
  for (std::size_t i = 0; i < 10; ++i) {
    if (kChargers[i].x != kChargers[i + 10].x ||
        kChargers[i].y != -9.2 || kChargers[i + 10].y != 9.2 ||
        (i > 0 && kChargers[i].x - kChargers[i - 1].x != 6.0)) {
      std::cerr << "chargers are not evenly distributed along both ends\n";
      return 1;
    }
  }
  std::array<int, kServiceZoneCount> robot_counts{};
  for (std::size_t ordinal = 0; ordinal < 100; ++ordinal) {
    ++robot_counts[service_zone_for_robot(ordinal)];
  }
  std::array<int, kDiningTableCenters.size()> table_zones{};
  std::array<int, kCorridors.size()> corridor_zones{};
  for (std::size_t zone = 0; zone < kServiceZoneCount; ++zone) {
    const Rectangle bounds = service_zone(zone);
    if (robot_counts[zone] != 10 ||
        !contains(bounds, kChargers[service_charger(zone, 0)]) ||
        !contains(bounds, kChargers[service_charger(zone, 1)])) {
      std::cerr << "invalid robot or charger assignment for service zone\n";
      return 1;
    }

    std::array<bool, kGridWidth * kGridHeight> local_visited{};
    std::queue<std::array<int, 2>> local_pending;
    const auto local_enqueue = [&](int x, int y) {
      if (!cell_is_walkable(x, y) || !contains(bounds, cell_center(x, y))) return;
      const int index = y * kGridWidth + x;
      if (!local_visited[index]) {
        local_visited[index] = true;
        local_pending.push({x, y});
      }
    };
    const Point charger = kChargers[service_charger(zone, 0)];
    local_enqueue(cell_x(charger.x), cell_y(charger.y));
    while (!local_pending.empty()) {
      const auto cell = local_pending.front();
      local_pending.pop();
      local_enqueue(cell[0] - 1, cell[1]);
      local_enqueue(cell[0] + 1, cell[1]);
      local_enqueue(cell[0], cell[1] - 1);
      local_enqueue(cell[0], cell[1] + 1);
    }
    const auto locally_reachable = [&](Point point) {
      const int x = cell_x(point.x);
      const int y = cell_y(point.y);
      return contains(bounds, point) && cell_is_walkable(x, y) &&
             local_visited[y * kGridWidth + x];
    };
    if (!locally_reachable(kChargers[service_charger(zone, 1)])) {
      std::cerr << "local chargers are disconnected\n";
      return 1;
    }
    for (std::size_t i = 0; i < kDiningTableCenters.size(); ++i) {
      const Point table = kDiningTableCenters[i];
      if (!contains(bounds, table)) continue;
      ++table_zones[i];
      if (!locally_reachable(delivery_point(table, false)) ||
          !locally_reachable(delivery_point(table, true))) {
        std::cerr << "table delivery point is unreachable within its zone\n";
        return 1;
      }
    }
    for (std::size_t i = 0; i < kCorridors.size(); ++i) {
      const Point corridor = kCorridors[i];
      if (!contains(bounds, corridor)) continue;
      ++corridor_zones[i];
      for (double direction : {-1.0, 1.0}) {
        const Point entry{corridor.x + direction * kCorridorLaneOffset,
                          direction * kCorridorHalfLength};
        const Point exit{entry.x, -direction * kCorridorHalfLength};
        if (!locally_reachable(entry) || !locally_reachable(exit)) {
          std::cerr << "zone corridor is not locally reachable\n";
          return 1;
        }
      }
    }
  }
  for (const int count : table_zones) {
    if (count != 1) {
      std::cerr << "each table must belong to exactly one zone\n";
      return 1;
    }
  }
  for (const int count : corridor_zones) {
    if (count != 1) {
      std::cerr << "each corridor must belong to exactly one zone\n";
      return 1;
    }
  }
  for (std::size_t i = 0; i < kDiningTableCenters.size(); ++i) {
    const Point table = kDiningTableCenters[i];
    if (is_walkable(table.x, table.y)) {
      std::cerr << "table center is walkable\n";
      return 1;
    }
    for (std::size_t chair = 0; chair < 4; ++chair) {
      const Point seat = dining_chair(i, chair);
      if (is_walkable(seat.x, seat.y)) {
        std::cerr << "chair center is walkable\n";
        return 1;
      }
    }
    const Point left{table.x - 1.4, table.y};
    const Point right{table.x + 1.4, table.y};
    const Point chair_left{table.x - 0.5, table.y + 1.0};
    const Point chair_right{table.x + 0.5, table.y + 1.0};
    if (!is_walkable(left.x, left.y) || !is_walkable(right.x, right.y) ||
        is_segment_walkable(left, right) ||
        !is_walkable(chair_left.x, chair_left.y) ||
        !is_walkable(chair_right.x, chair_right.y) ||
        is_segment_walkable(chair_left, chair_right)) {
      std::cerr << "path segment crosses a table or chair\n";
      return 1;
    }
  }
  for (int y = 0; y < kGridHeight; ++y) {
    for (int x = 0; x < kGridWidth; ++x) {
      if (!cell_is_walkable(x, y)) continue;
      const Point center = cell_center(x, y);
      for (double dx : {-0.125, 0.0, 0.125}) {
        for (double dy : {-0.125, 0.0, 0.125}) {
          if (!is_walkable(center.x + dx, center.y + dy)) {
            std::cerr << "walkable cell overlaps an obstacle\n";
            return 1;
          }
        }
      }
    }
  }
  return 0;
}
