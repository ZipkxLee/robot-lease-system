#include "lease_rviz/fleet_traffic.hpp"

#include <iostream>
#include <vector>

int main() {
  using namespace lease_rviz;
  const Point first{0.0, -0.4};
  const Point second{0.0, 0.4};
  const Point first_goal{0.0, 1.5};
  const Point second_goal{0.0, -1.5};
  const Rectangle corridor{-0.75, -2.0, 0.75, 2.0};

  if (segment_clear_of_robot(first, first_goal, second) ||
      segment_clear_of_robot(second, second_goal, first)) {
    std::cerr << "head-on paths should be blocked\n";
    return 1;
  }
  Point yield{};
  if (!find_yield_target(second, second_goal, 102, {first}, yield, &corridor) ||
      !is_segment_walkable(second, yield) ||
      !is_segment_walkable(yield, second_goal) ||
      !segment_clear_of_robot(second, yield, first) ||
      !segment_clear_of_robot(first, first_goal, yield)) {
    std::cerr << "yielding did not safely clear the opposing path\n";
    return 1;
  }
  if (yield.x < corridor.min_x || yield.x > corridor.max_x ||
      yield.y < corridor.min_y || yield.y > corridor.max_y) {
    std::cerr << "yield target left the leased corridor\n";
    return 1;
  }
  if (!segment_clear_of_robot(yield, second_goal, first_goal)) {
    std::cerr << "yielding robot cannot continue after the other passes\n";
    return 1;
  }

  const Point left{-7.4, -6.0};
  const Point right{-4.6, -6.0};
  if (!is_walkable(left.x, left.y) || !is_walkable(right.x, right.y) ||
      is_segment_walkable(left, right) ||
      segment_clear_of_robot({0.0, -2.0}, {0.0, 2.0}, {0.0, 0.0})) {
    std::cerr << "swept movement crossed an obstacle or robot\n";
    return 1;
  }
  const std::vector<Point> surrounded{
      {0.0, 0.6}, {0.6, 0.0}, {0.0, -0.6}, {-0.6, 0.0}};
  if (find_yield_target({0.0, 0.0}, {0.0, 1.0}, 102, surrounded, yield)) {
    std::cerr << "yielding must not move through surrounding robots\n";
    return 1;
  }
  return 0;
}
