#include "lease_rviz/fleet_map.hpp"

#include <cmath>
#include <iostream>

int main() {
  using namespace lease_rviz;
  for (std::size_t i = 0; i < kChargers.size(); ++i) {
    const Point charger = kChargers[i];
    if (is_in_charging_waiting_zone(i, charger.x, charger.y) ||
        !is_in_charging_waiting_zone(i, charger.x + 0.71, charger.y) ||
        is_in_charging_waiting_zone(i, charger.x + 1.41, charger.y)) {
      std::cerr << "invalid waiting-zone boundary for charger " << i << '\n';
      return 1;
    }

    bool found = false;
    for (int y = 0; y < kGridHeight && !found; ++y) {
      for (int x = 0; x < kGridWidth && !found; ++x) {
        const Point point = cell_center(x, y);
        if (!cell_is_walkable(x, y) ||
            !is_in_charging_waiting_zone(i, point.x, point.y)) continue;
        bool clear = true;
        for (const Point &other : kChargers) {
          if (std::hypot(point.x - other.x, point.y - other.y) <
              kChargingWaitingMinRadius) {
            clear = false;
            break;
          }
        }
        found = clear;
      }
    }
    if (!found) {
      std::cerr << "no walkable waiting point for charger " << i << '\n';
      return 1;
    }
  }
  if (is_in_charging_waiting_zone(kChargers.size(), 0.0, 0.0) ||
      is_in_charging_waiting_zone(0.0, 0.0)) {
    std::cerr << "invalid or central waiting zone\n";
    return 1;
  }
  return 0;
}
