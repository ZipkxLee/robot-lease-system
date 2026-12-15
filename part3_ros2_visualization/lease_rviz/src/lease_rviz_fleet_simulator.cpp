#include "lease/auth.h"
#include "lease/protocol.h"
#include "lease/socket.h"
#include "lease_rviz/fleet_map.hpp"
#include "lease_rviz/fleet_traffic.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

#include "rclcpp/rclcpp.hpp"
#include "std_msgs/msg/u_int32_multi_array.hpp"

namespace {
using Clock = std::chrono::steady_clock;
using lease_rviz::Point;

constexpr uint16_t kResponseFlag = 1u;
constexpr int kTimeoutMs = LS_DEFAULT_TIMEOUT_MS;
constexpr uint8_t kChargerType = 1;
constexpr uint8_t kCorridorType = 2;
constexpr uint16_t kLeaseTtlSeconds = 30;
constexpr auto kStatusPeriod = std::chrono::milliseconds(500);
constexpr auto kRetryPeriod = std::chrono::milliseconds(500);
constexpr auto kRenewPeriod = std::chrono::seconds(10);
constexpr auto kWorkerPeriod = std::chrono::milliseconds(100);
constexpr double kLowBatteryPercent = 40.0;
constexpr double kIdleBatteryDrainPerSecond = 0.05;
constexpr double kRobotMinSeparation = lease_rviz::kRobotMinSeparation;
constexpr auto kBlockedReplanDelay = std::chrono::seconds(1);
constexpr auto kYieldDelay = std::chrono::seconds(2);
constexpr auto kYieldPause = std::chrono::seconds(1);
constexpr auto kChargerBlockedDelay = std::chrono::seconds(5);
constexpr auto kChargerQueueRetryPeriod = std::chrono::milliseconds(500);
constexpr auto kDeliveryDuration = std::chrono::seconds(2);
constexpr int kGridCellCount = lease_rviz::kGridWidth * lease_rviz::kGridHeight;

enum class Phase {
  kMoveToWaypoint,
  kDelivering,
  kAcquireCorridor,
  kCrossCorridor,
  kApproachCharger,
  kAcquireCharger,
  kMoveToCharger,
  kCharging,
  kWaitingForCharger
};

enum class PowerState : uint8_t {
  kOnline = LS_ROBOT_POWER_ONLINE,
  kManualOff = LS_ROBOT_POWER_MANUAL_OFF,
  kDepleted = LS_ROBOT_POWER_DEPLETED
};

enum class PowerCommand : uint32_t {
  kNone = 0,
  kPowerOff = LS_ROBOT_COMMAND_POWER_OFF,
  kReboot = LS_ROBOT_COMMAND_REBOOT,
  kRescueReset = LS_ROBOT_COMMAND_RESCUE_RESET
};

struct Robot {
  uint32_t id{0};
  uint8_t corridor_index{0};
  uint8_t charger_index{0};
  std::size_t zone_index{0};
  std::size_t destination_table{0};
  int socket{-1};
  uint32_t next_request_id{1};
  uint64_t lease_id{0};
  double x{0.0};
  double y{0.0};
  double battery{0.0};
  PowerState power_state{PowerState::kOnline};
  bool powered{true};
  bool seeking_charger{false};
  bool direct_delivery{false};
  Point destination{};
  Point corridor_entry{};
  Point corridor_exit{};
  Point charger_approach_target{};
  std::vector<Point> path;
  size_t path_cursor{0};
  size_t corridor_entry_cursor{0};
  size_t corridor_exit_cursor{0};
  std::mt19937 random;
  Phase phase{Phase::kMoveToWaypoint};
  Clock::time_point retry_at{};
  Clock::time_point last_status{};
  Clock::time_point last_heartbeat{};
  Clock::time_point last_renewal{};
  Clock::time_point last_update{};
  Clock::time_point last_warning{};
  Clock::time_point blocked_since{};
  Clock::time_point last_replan_at{};
  uint32_t blocked_by{0};
  Point yield_target{};
  bool yielding{false};
  Clock::time_point yield_pause_until{};
  Clock::time_point delivery_until{};
};

int cell_index(int x, int y) {
  return y * lease_rviz::kGridWidth + x;
}

const std::array<bool, kGridCellCount> &walkable_cells() {
  static const auto cells = [] {
    std::array<bool, kGridCellCount> result{};
    for (int y = 0; y < lease_rviz::kGridHeight; ++y) {
      for (int x = 0; x < lease_rviz::kGridWidth; ++x) {
        result[cell_index(x, y)] = lease_rviz::cell_is_walkable(x, y);
      }
    }
    return result;
  }();
  return cells;
}

int manhattan_distance(int first, int second) {
  const int first_x = first % lease_rviz::kGridWidth;
  const int first_y = first / lease_rviz::kGridWidth;
  const int second_x = second % lease_rviz::kGridWidth;
  const int second_y = second / lease_rviz::kGridWidth;
  return std::abs(first_x - second_x) + std::abs(first_y - second_y);
}

Point random_free_point(std::mt19937 &random,
                        const std::vector<Point> &avoid,
                        double min_distance, lease_rviz::Rectangle bounds) {
  std::uniform_int_distribution<int> x_distribution(
      lease_rviz::cell_x(bounds.min_x), lease_rviz::cell_x(bounds.max_x));
  std::uniform_int_distribution<int> y_distribution(
      0, lease_rviz::kGridHeight - 1);
  for (int attempt = 0; attempt < kGridCellCount; ++attempt) {
    const int x = x_distribution(random);
    const int y = y_distribution(random);
    if (!lease_rviz::cell_is_walkable(x, y)) continue;
    const Point point = lease_rviz::cell_center(x, y);
    if (!lease_rviz::contains(bounds, point)) continue;
    if (lease_rviz::is_in_charging_waiting_zone(point.x, point.y)) continue;
    const bool separated = std::all_of(
        avoid.begin(), avoid.end(), [&point, min_distance](const Point &other) {
          return std::hypot(point.x - other.x, point.y - other.y) >= min_distance;
        });
    if (separated) return point;
  }
  throw std::runtime_error("could not find a free, separated point on the map");
}
}  // namespace

class LeaseRvizFleetSimulator final : public rclcpp::Node {
 public:
  LeaseRvizFleetSimulator() : Node("lease_rviz_fleet_simulator") {
    host_ = declare_parameter<std::string>("host", "127.0.0.1");
    const int port = declare_parameter<int>("port", 17077);
    credentials_path_ = declare_parameter<std::string>(
        "credentials_file",
        std::getenv("LEASE_CREDENTIALS_FILE")
            ? std::getenv("LEASE_CREDENTIALS_FILE")
            : "");
    robot_count_ = declare_parameter<int>("robot_count", 100);
    first_robot_id_ = declare_parameter<int>("first_robot_id", 101);
    battery_drain_per_second_ =
        declare_parameter<double>("battery_drain_percent_per_second", 0.2);
    charge_rate_per_second_ =
        declare_parameter<double>("charge_percent_per_second", 10.0);
    movement_speed_ = declare_parameter<double>("movement_speed_mps", 0.8);

    if (port < 1 || port > 65535) {
      throw std::invalid_argument("port must be between 1 and 65535");
    }
    if (credentials_path_.empty()) {
      throw std::invalid_argument(
          "credentials_file or LEASE_CREDENTIALS_FILE is required");
    }
    const char *tls_ca_path = std::getenv("LEASE_TLS_CA");
    if (!tls_ca_path || !*tls_ca_path) {
      throw std::invalid_argument("LEASE_TLS_CA is required for TLS 1.3");
    }
    if (robot_count_ < 1 || robot_count_ > 400 || first_robot_id_ < 1 ||
        first_robot_id_ + robot_count_ - 1 > 500) {
      throw std::invalid_argument(
          "robot_count must be 1..400 and robot IDs must fit 1..500");
    }
    ls_credential *credentials = nullptr;
    size_t credential_count = 0;
    if (ls_load_credentials_file(credentials_path_.c_str(), &credentials,
                                 &credential_count) != 0) {
      throw std::runtime_error(std::string("could not load robot credentials: ") +
                               std::strerror(errno));
    }
    for (int i = 0; i < robot_count_; ++i) {
      ls_credential selected{};
      const uint32_t id = static_cast<uint32_t>(first_robot_id_ + i);
      if (ls_select_credential(credentials, credential_count, id,
                               LS_PERMISSION_ROBOT_OPS, &selected) != 0) {
        ls_free_credentials(credentials, credential_count);
        throw std::runtime_error("missing robot-operation credential for ID " +
                                 std::to_string(id));
      }
      ls_clear_credential(&selected);
    }
    ls_free_credentials(credentials, credential_count);
    if (battery_drain_per_second_ <= 0.0 || charge_rate_per_second_ <= 0.0 ||
        movement_speed_ <= 0.0) {
      throw std::invalid_argument("fleet simulation rates must be positive");
    }

    port_ = std::to_string(port);
    const auto now = Clock::now();
    robots_.reserve(static_cast<size_t>(robot_count_));
    std::vector<Point> initial_positions;
    initial_positions.reserve(static_cast<size_t>(robot_count_));
    for (int i = 0; i < robot_count_; ++i) {
      Robot robot;
      robot.id = static_cast<uint32_t>(first_robot_id_ + i);
      robot.zone_index = lease_rviz::service_zone_for_robot(
          static_cast<std::size_t>(i));
      robot.random.seed(robot.id * 7919u);
      const Point start = random_free_point(
          robot.random, initial_positions, kRobotMinSeparation,
          lease_rviz::service_zone(robot.zone_index));
      robot.x = start.x;
      robot.y = start.y;
      initial_positions.push_back(start);
      robot.battery = static_cast<double>(15 + (i * 37) % 86);
      robot.charger_index = nearest_charger(robot);
      robot.seeking_charger = robot.battery < kLowBatteryPercent;
      if (robot.seeking_charger) {
        robot.phase = Phase::kAcquireCharger;
      } else {
        robot.phase = Phase::kMoveToWaypoint;
        if (!plan_random_trip(robot)) {
          throw std::runtime_error(
              "could not plan an initial waypoint through a corridor");
        }
      }
      robot.retry_at = now;
      robot.last_status = now - kStatusPeriod;
      robot.last_update = now;
      robots_.push_back(std::move(robot));
    }

    power_commands_.assign(robots_.size(), PowerCommand::kNone);
    power_subscription_ =
        create_subscription<std_msgs::msg::UInt32MultiArray>(
            "lease_robot_power_control", rclcpp::QoS(10),
            [this](const std_msgs::msg::UInt32MultiArray::SharedPtr message) {
              if (message->data.size() != 2) {
                RCLCPP_WARN(get_logger(),
                            "ignoring malformed robot power command");
                return;
              }
              const uint32_t robot_id = message->data[0];
              const uint32_t raw_command = message->data[1];
              if (robot_id < static_cast<uint32_t>(first_robot_id_) ||
                  robot_id >= static_cast<uint32_t>(first_robot_id_ +
                                                    robot_count_) ||
                  raw_command < static_cast<uint32_t>(PowerCommand::kPowerOff) ||
                  raw_command >
                      static_cast<uint32_t>(PowerCommand::kRescueReset)) {
                RCLCPP_WARN(get_logger(),
                            "ignoring invalid robot power command");
                return;
              }
              const size_t index =
                  static_cast<size_t>(robot_id - first_robot_id_);
              std::lock_guard<std::mutex> lock(command_mutex_);
              power_commands_[index] =
                  static_cast<PowerCommand>(raw_command);
            });

    workers_.reserve(robots_.size());
    try {
      for (size_t i = 0; i < robots_.size(); ++i) {
        workers_.emplace_back([this, i] { run_robot(i); });
      }
    } catch (...) {
      stopping_.store(true);
      join_workers();
      throw;
    }

    RCLCPP_INFO(get_logger(),
                "started %d autonomous robots (IDs %d..%d), %d chargers, map %.0fx%.0fm",
                robot_count_, first_robot_id_,
                first_robot_id_ + robot_count_ - 1, lease_rviz::kChargerCount,
                lease_rviz::kMapMaxX - lease_rviz::kMapMinX,
                lease_rviz::kMapMaxY - lease_rviz::kMapMinY);
  }

  ~LeaseRvizFleetSimulator() override {
    stopping_.store(true);
    join_workers();
  }

 private:
  void join_workers() {
    for (std::thread &worker : workers_) {
      if (worker.joinable()) worker.join();
    }
  }

  uint8_t resource_index(uint8_t type, const Robot &robot) const {
    return type == kChargerType ? robot.charger_index : robot.corridor_index;
  }

  uint8_t nearest_charger(const Robot &robot) const {
    size_t nearest = lease_rviz::service_charger(robot.zone_index, 0);
    double best_distance = std::numeric_limits<double>::max();
    for (size_t side = 0; side < 2; ++side) {
      const size_t i = lease_rviz::service_charger(robot.zone_index, side);
      const Point charger = lease_rviz::kChargers[i];
      const double distance =
          std::hypot(charger.x - robot.x, charger.y - robot.y);
      if (distance < best_distance) {
        nearest = i;
        best_distance = distance;
      }
    }
    return static_cast<uint8_t>(nearest);
  }

  bool find_path(Point start_point, Point destination, uint32_t robot_id,
                 std::vector<Point> &path, bool avoid_robots = false,
                 const lease_rviz::Rectangle *bounds = nullptr) const {
    const auto zone = lease_rviz::service_zone_for_robot(
        robot_id - static_cast<uint32_t>(first_robot_id_));
    lease_rviz::Rectangle allowed = lease_rviz::service_zone(zone);
    if (bounds) {
      allowed.min_x = std::max(allowed.min_x, bounds->min_x);
      allowed.min_y = std::max(allowed.min_y, bounds->min_y);
      allowed.max_x = std::min(allowed.max_x, bounds->max_x);
      allowed.max_y = std::min(allowed.max_y, bounds->max_y);
    }
    if (!lease_rviz::contains(allowed, start_point) ||
        !lease_rviz::contains(allowed, destination)) return false;
    const int start_x = lease_rviz::cell_x(start_point.x);
    const int start_y = lease_rviz::cell_y(start_point.y);
    const int goal_x = lease_rviz::cell_x(destination.x);
    const int goal_y = lease_rviz::cell_y(destination.y);
    std::vector<Point> other_positions;
    if (avoid_robots) {
      std::lock_guard<std::mutex> position_lock(position_mutex_);
      for (const Robot &other : robots_) {
        if (other.id != robot_id) other_positions.push_back({other.x, other.y});
      }
    }
    const auto cell_is_free = [&](int x, int y) {
      if (x < 0 || x >= lease_rviz::kGridWidth || y < 0 ||
          y >= lease_rviz::kGridHeight || !walkable_cells()[cell_index(x, y)]) {
        return false;
      }
      if (x == start_x && y == start_y) return true;
      const Point center = lease_rviz::cell_center(x, y);
      if (!lease_rviz::contains(allowed, center)) return false;
      for (const Point other : other_positions) {
        if (std::hypot(center.x - other.x, center.y - other.y) <
            kRobotMinSeparation) {
          return false;
        }
      }
      return true;
    };
    if (!cell_is_free(start_x, start_y) || !cell_is_free(goal_x, goal_y)) {
      return false;
    }

    const int start = cell_index(start_x, start_y);
    const int goal = cell_index(goal_x, goal_y);
    using QueueEntry = std::pair<int, int>;
    std::priority_queue<QueueEntry, std::vector<QueueEntry>,
                        std::greater<QueueEntry>> open;
    std::vector<int> costs(kGridCellCount, std::numeric_limits<int>::max());
    std::vector<int> parents(kGridCellCount, -1);
    std::vector<bool> visited(kGridCellCount, false);
    costs[start] = 0;
    open.emplace(manhattan_distance(start, goal), start);

    constexpr std::array<std::array<int, 2>, 4> kDirections{{
        {{1, 0}}, {{-1, 0}}, {{0, 1}}, {{0, -1}},
    }};
    while (!open.empty()) {
      const int current = open.top().second;
      open.pop();
      if (visited[current]) continue;
      visited[current] = true;
      if (current == goal) break;

      const int current_x = current % lease_rviz::kGridWidth;
      const int current_y = current / lease_rviz::kGridWidth;
      for (const auto &direction : kDirections) {
        const int next_x = current_x + direction[0];
        const int next_y = current_y + direction[1];
        if (!cell_is_free(next_x, next_y)) continue;
        const int next = cell_index(next_x, next_y);
        const int next_cost = costs[current] + 1;
        if (next_cost >= costs[next]) continue;
        costs[next] = next_cost;
        parents[next] = current;
        open.emplace(next_cost + manhattan_distance(next, goal), next);
      }
    }
    if (start != goal && parents[goal] < 0) return false;

    std::vector<Point> reversed_path;
    for (int current = goal;; current = parents[current]) {
      reversed_path.push_back(
          lease_rviz::cell_center(current % lease_rviz::kGridWidth,
                                  current / lease_rviz::kGridWidth));
      if (current == start) break;
      if (parents[current] < 0) return false;
    }
    path.assign(reversed_path.rbegin(), reversed_path.rend());
    if (path.size() == 1) path.push_back(destination);
    path.front() = start_point;
    path.back() = destination;
    return true;
  }

  bool plan_path(Robot &robot, Point destination,
                 bool avoid_robots = false,
                 const lease_rviz::Rectangle *bounds = nullptr) const {
    if (!find_path({robot.x, robot.y}, destination, robot.id, robot.path,
                   avoid_robots, bounds)) {
      return false;
    }
    robot.path_cursor = robot.path.size() > 1 ? 1 : 0;
    return true;
  }

  bool plan_random_trip(Robot &robot) {
    const auto bounds = lease_rviz::service_zone(robot.zone_index);
    std::vector<std::pair<Point, std::size_t>> destinations;
    for (std::size_t i = 0; i < lease_rviz::kDiningTableCenters.size(); ++i) {
      const Point table = lease_rviz::kDiningTableCenters[i];
      if (!lease_rviz::contains(bounds, table)) continue;
      for (bool upper : {false, true}) {
        const Point target = lease_rviz::delivery_point(table, upper);
        if (lease_rviz::contains(bounds, target) &&
            lease_rviz::cell_is_walkable(lease_rviz::cell_x(target.x),
                                         lease_rviz::cell_y(target.y)) &&
            std::hypot(target.x - robot.x, target.y - robot.y) >= 4.0) {
          destinations.emplace_back(target, i);
        }
      }
    }
    std::shuffle(destinations.begin(), destinations.end(), robot.random);
    for (const auto &destination : destinations) {
      lease_rviz::Rectangle direct_bounds = bounds;
      if (robot.y >= lease_rviz::kCorridorHalfLength &&
          destination.first.y >= lease_rviz::kCorridorHalfLength) {
        direct_bounds.min_y = lease_rviz::kCorridorHalfLength;
      } else if (robot.y <= -lease_rviz::kCorridorHalfLength &&
                 destination.first.y <= -lease_rviz::kCorridorHalfLength) {
        direct_bounds.max_y = -lease_rviz::kCorridorHalfLength;
      } else {
        continue;
      }
      std::vector<Point> direct_path;
      if (!find_path({robot.x, robot.y}, destination.first, robot.id,
                     direct_path, false, &direct_bounds)) continue;
      robot.destination = destination.first;
      robot.destination_table = destination.second;
      robot.direct_delivery = true;
      robot.path = std::move(direct_path);
      robot.path_cursor = 1;
      robot.corridor_entry_cursor = 0;
      robot.corridor_exit_cursor = 0;
      return true;
    }
    std::vector<std::size_t> corridors;
    for (std::size_t i = 0; i < lease_rviz::kCorridors.size(); ++i) {
      const Point center = lease_rviz::kCorridors[i];
      if (lease_rviz::contains(
              bounds, {center.x - lease_rviz::kCorridorLaneOffset, center.y}) &&
          lease_rviz::contains(
              bounds, {center.x + lease_rviz::kCorridorLaneOffset, center.y})) {
        corridors.push_back(i);
      }
    }
    std::shuffle(corridors.begin(), corridors.end(), robot.random);
    const double first_direction = robot.random() % 2 == 0 ? 1.0 : -1.0;
    for (const auto &destination : destinations) {
      for (const std::size_t corridor : corridors) {
        const Point center = lease_rviz::kCorridors[corridor];
        for (const double direction : {first_direction, -first_direction}) {
          const Point entry{center.x + direction * lease_rviz::kCorridorLaneOffset,
                            center.y + direction * lease_rviz::kCorridorHalfLength};
          const Point exit{entry.x,
                           center.y - direction * lease_rviz::kCorridorHalfLength};
          std::vector<Point> approach;
          std::vector<Point> crossing;
          std::vector<Point> departure;
          if (!find_path({robot.x, robot.y}, entry, robot.id, approach) ||
              !find_path(entry, exit, robot.id, crossing) ||
              !find_path(exit, destination.first, robot.id, departure)) continue;

          robot.destination = destination.first;
          robot.destination_table = destination.second;
          robot.direct_delivery = false;
          robot.corridor_index = static_cast<uint8_t>(corridor);
          robot.corridor_entry = entry;
          robot.corridor_exit = exit;
          robot.path = std::move(approach);
          robot.corridor_entry_cursor = robot.path.size() - 1;
          robot.path.insert(robot.path.end(), crossing.begin() + 1, crossing.end());
          robot.corridor_exit_cursor = robot.path.size() - 1;
          robot.path.insert(robot.path.end(), departure.begin() + 1, departure.end());
          robot.path_cursor = 1;
          return true;
        }
      }
    }
    return false;
  }

  bool replan_around_robots(Robot &robot) const {
    if (robot.phase == Phase::kCrossCorridor) {
      const Point center = lease_rviz::kCorridors[robot.corridor_index];
      const lease_rviz::Rectangle bounds{
          center.x - lease_rviz::kCorridorWidth / 2.0,
          center.y - lease_rviz::kCorridorHalfLength,
          center.x + lease_rviz::kCorridorWidth / 2.0,
          center.y + lease_rviz::kCorridorHalfLength};
      std::vector<Point> crossing;
      if (!find_path({robot.x, robot.y}, robot.corridor_exit, robot.id,
                     crossing, true, &bounds)) return false;
      const size_t new_exit_cursor = crossing.size() - 1;
      crossing.insert(crossing.end(),
                      robot.path.begin() + robot.corridor_exit_cursor + 1,
                      robot.path.end());
      robot.corridor_entry_cursor = 0;
      robot.corridor_exit_cursor = new_exit_cursor;
      robot.path = std::move(crossing);
      robot.path_cursor = robot.path.size() > 1 ? 1 : 0;
      return true;
    }
    if (robot.phase == Phase::kMoveToCharger) {
      return plan_path(robot, lease_rviz::kChargers[robot.charger_index], true);
    }
    if (robot.phase == Phase::kApproachCharger) {
      return plan_path(robot, robot.charger_approach_target, true);
    }
    if (robot.phase != Phase::kMoveToWaypoint) return false;

    if (robot.path_cursor > robot.corridor_exit_cursor) {
      lease_rviz::Rectangle bounds = lease_rviz::service_zone(robot.zone_index);
      if (robot.direct_delivery) {
        if (robot.destination.y >= lease_rviz::kCorridorHalfLength) {
          bounds.min_y = lease_rviz::kCorridorHalfLength;
        } else {
          bounds.max_y = -lease_rviz::kCorridorHalfLength;
        }
      }
      if (!plan_path(robot, robot.destination, true,
                     robot.direct_delivery ? &bounds : nullptr)) return false;
      robot.corridor_entry_cursor = 0;
      robot.corridor_exit_cursor = 0;
      return true;
    }

    std::vector<Point> approach;
    std::vector<Point> crossing;
    std::vector<Point> departure;
    if (!find_path({robot.x, robot.y}, robot.corridor_entry, robot.id,
                   approach, true) ||
        !find_path(robot.corridor_entry, robot.corridor_exit, robot.id,
                   crossing) ||
        !find_path(robot.corridor_exit, robot.destination, robot.id,
                   departure, true)) {
      return false;
    }
    robot.path = std::move(approach);
    robot.corridor_entry_cursor = robot.path.size() - 1;
    robot.path.insert(robot.path.end(), crossing.begin() + 1, crossing.end());
    robot.corridor_exit_cursor = robot.path.size() - 1;
    robot.path.insert(robot.path.end(), departure.begin() + 1,
                      departure.end());
    robot.path_cursor = robot.path.size() > 1 ? 1 : 0;
    return true;
  }

  bool transact(Robot &robot, uint8_t opcode, const uint8_t *body,
                uint32_t body_len, ls_packet &reply) {
    const uint32_t request_id = robot.next_request_id++;
    if (robot.next_request_id == 0) robot.next_request_id = 1;
    return ls_send_packet(robot.socket, opcode, 0, request_id, body, body_len,
                          kTimeoutMs) == 0 &&
           ls_recv_packet(robot.socket, &reply, kTimeoutMs) == 0 &&
           reply.opcode == opcode && (reply.flags & kResponseFlag) != 0 &&
           reply.request_id == request_id && reply.payload_len >= 4;
  }

  bool connect_and_authenticate(Robot &robot) {
    robot.socket = ls_connect_tcp(host_.c_str(), port_.c_str(), kTimeoutMs);
    if (robot.socket < 0) return false;

    ls_credential credential{};
    const bool credential_loaded =
        ls_load_credential_for_id(credentials_path_.c_str(), robot.id,
                                  LS_PERMISSION_ROBOT_OPS, &credential) == 0;
    const bool authenticated =
        credential_loaded &&
        ls_client_authenticate(robot.socket, &credential, kTimeoutMs) == 0;
    ls_clear_credential(&credential);
    if (!authenticated) {
      close_connection(robot);
      return false;
    }
    robot.next_request_id = 3;
    const auto now = Clock::now();
    robot.last_status = now - kStatusPeriod;
    robot.last_heartbeat = now;
    robot.last_update = now;
    return true;
  }

  void close_connection(Robot &robot) {
    if (robot.socket >= 0) {
      ls_close_tcp(robot.socket);
      robot.socket = -1;
    }
  }

  bool acquire_lease(Robot &robot, uint8_t type, bool &transport_ok) {
    uint8_t body[4]{};
    body[0] = type;
    body[1] = resource_index(type, robot);
    ls_put_u16(body + 2, kLeaseTtlSeconds);
    ls_packet reply{};
    transport_ok = transact(robot, LS_OP_REQUEST_LEASE, body, sizeof(body), reply);
    if (!transport_ok) return false;

    const uint32_t status = ls_get_u32(reply.payload);
    if (status == LS_STATUS_BUSY) return false;
    if (status != LS_STATUS_OK || reply.payload_len != 20) {
      RCLCPP_WARN(get_logger(), "robot %u lease request failed (status %u)",
                  robot.id, status);
      return false;
    }
    robot.lease_id = ls_get_u64(reply.payload + 4);
    robot.last_renewal = Clock::now();
    return robot.lease_id != 0;
  }

  bool renew_lease(Robot &robot, bool &transport_ok) {
    uint8_t body[10]{};
    ls_put_u64(body, robot.lease_id);
    ls_put_u16(body + 8, kLeaseTtlSeconds);
    ls_packet reply{};
    transport_ok = transact(robot, LS_OP_RENEW_LEASE, body, sizeof(body), reply);
    if (!transport_ok) return false;
    if (ls_get_u32(reply.payload) != LS_STATUS_OK) return false;
    robot.last_renewal = Clock::now();
    return true;
  }

  bool release_lease(Robot &robot, bool &transport_ok) {
    if (robot.lease_id == 0) {
      transport_ok = true;
      return true;
    }
    uint8_t body[8];
    ls_put_u64(body, robot.lease_id);
    ls_packet reply{};
    transport_ok = transact(robot, LS_OP_RELEASE_LEASE, body, sizeof(body), reply);
    const bool released =
        transport_ok && ls_get_u32(reply.payload) == LS_STATUS_OK;
    robot.lease_id = 0;
    if (!released && transport_ok) {
      RCLCPP_WARN(get_logger(), "robot %u lease release was rejected",
                  robot.id);
    }
    return released;
  }

  bool report_status(Robot &robot) {
    uint8_t body[16]{};
    ls_put_u32(body, robot.id);
    body[4] = static_cast<uint8_t>(
        std::clamp(std::lround(robot.battery), 0l, 100l));
    body[5] = static_cast<uint8_t>(robot.power_state);
    ls_put_f32(body + 8, static_cast<float>(robot.x));
    ls_put_f32(body + 12, static_cast<float>(robot.y));
    ls_packet reply{};
    return transact(robot, LS_OP_STATUS, body, sizeof(body), reply) &&
           ls_get_u32(reply.payload) == LS_STATUS_OK;
  }

  bool heartbeat(Robot &robot) {
    ls_packet reply{};
    return transact(robot, LS_OP_HEARTBEAT, nullptr, 0, reply) &&
           ls_get_u32(reply.payload) == LS_STATUS_OK;
  }

  bool move_toward(Robot &robot, Point target, double &budget) {
    std::lock_guard<std::mutex> position_lock(position_mutex_);
    const double dx = target.x - robot.x;
    const double dy = target.y - robot.y;
    const double distance = std::hypot(dx, dy);
    const double step = budget;
    const double scale = distance <= step || distance < 1e-6
                             ? 1.0
                             : step / distance;
    const double next_x = robot.x + dx * scale;
    const double next_y = robot.y + dy * scale;
    if (!lease_rviz::contains(lease_rviz::service_zone(robot.zone_index),
                              {next_x, next_y})) {
      RCLCPP_ERROR_THROTTLE(get_logger(), *get_clock(), 5000,
                            "robot %u blocked by service zone boundary from "
                            "(%.17g, %.17g) toward (%.17g, %.17g), next "
                            "(%.17g, %.17g), zone %zu",
                            robot.id, robot.x, robot.y, target.x, target.y,
                            next_x, next_y, robot.zone_index + 1);
      return false;
    }
    if (!lease_rviz::is_segment_walkable({robot.x, robot.y},
                                         {next_x, next_y})) {
      RCLCPP_ERROR_THROTTLE(get_logger(), *get_clock(), 5000,
                            "robot %u blocked by map obstacle from (%.2f, %.2f) "
                            "toward (%.2f, %.2f), phase %d",
                            robot.id, robot.x, robot.y, target.x, target.y,
                            static_cast<int>(robot.phase));
      if (robot.blocked_since == Clock::time_point{}) {
        robot.blocked_since = Clock::now();
        robot.last_replan_at = robot.blocked_since;
      }
      robot.blocked_by = 0;
      return false;
    }
    for (const Robot &other : robots_) {
      if (other.id != robot.id &&
          !lease_rviz::segment_clear_of_robot(
              {robot.x, robot.y}, {next_x, next_y}, {other.x, other.y})) {
        if (robot.blocked_since == Clock::time_point{}) {
          robot.blocked_since = Clock::now();
          robot.last_replan_at = robot.blocked_since;
        }
        robot.blocked_by = other.id;
        return false;
      }
    }
    budget = std::max(0.0, budget - std::hypot(next_x - robot.x, next_y - robot.y));
    robot.x = next_x;
    robot.y = next_y;
    robot.blocked_since = {};
    robot.last_replan_at = {};
    robot.blocked_by = 0;
    if (distance <= step || distance < 1e-6) {
      return true;
    }
    return false;
  }

  bool follow_yield(Robot &robot, double &budget) {
    if (!robot.yielding) return false;
    const auto now = Clock::now();
    if (robot.yield_pause_until == Clock::time_point{}) {
      if (move_toward(robot, robot.yield_target, budget)) {
        robot.yield_pause_until = now + kYieldPause;
      } else if (robot.blocked_since != Clock::time_point{} &&
                 now - robot.blocked_since >= kYieldDelay &&
                 now - robot.last_replan_at >= kBlockedReplanDelay) {
        if (replan_around_robots(robot) ||
            (robot.path_cursor < robot.path.size() &&
             lease_rviz::is_segment_walkable(
                 {robot.x, robot.y}, robot.path[robot.path_cursor]))) {
          robot.yielding = false;
          robot.blocked_since = {};
          robot.last_replan_at = {};
          robot.blocked_by = 0;
        } else if (!start_yield(robot)) {
          robot.last_replan_at = now;
          RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                               "robot %u has no safe yielding path", robot.id);
        }
      }
      return true;
    }
    if (now >= robot.yield_pause_until) {
      robot.yielding = false;
      robot.yield_pause_until = {};
      if (!replan_around_robots(robot)) {
        robot.blocked_since = now;
        robot.last_replan_at = now;
      }
    }
    return true;
  }

  bool follow_path(Robot &robot, double dt) {
    double budget = movement_speed_ * dt;
    if (follow_yield(robot, budget)) return false;
    while (robot.path_cursor < robot.path.size()) {
      if (!move_toward(robot, robot.path[robot.path_cursor], budget)) return false;
      ++robot.path_cursor;
      if (budget <= 0.0) break;
    }
    return robot.path_cursor >= robot.path.size();
  }

  bool follow_path_through(Robot &robot, size_t stop_cursor, double dt) {
    double budget = movement_speed_ * dt;
    if (follow_yield(robot, budget)) return false;
    while (robot.path_cursor < robot.path.size() &&
           robot.path_cursor <= stop_cursor) {
      if (!move_toward(robot, robot.path[robot.path_cursor], budget)) return false;
      ++robot.path_cursor;
      if (budget <= 0.0) break;
    }
    return robot.path_cursor > stop_cursor;
  }

  bool start_yield(Robot &robot) {
    if (robot.path_cursor >= robot.path.size()) return false;
    std::vector<Point> other_positions;
    std::lock_guard<std::mutex> position_lock(position_mutex_);
    for (const Robot &other : robots_) {
      if (other.id != robot.id) other_positions.push_back({other.x, other.y});
    }
    const Point center = lease_rviz::kCorridors[robot.corridor_index];
    lease_rviz::Rectangle bounds = lease_rviz::service_zone(robot.zone_index);
    if (robot.phase == Phase::kCrossCorridor) {
      bounds.min_x = std::max(bounds.min_x,
                              center.x - lease_rviz::kCorridorWidth / 2.0);
      bounds.min_y = std::max(bounds.min_y,
                              center.y - lease_rviz::kCorridorHalfLength);
      bounds.max_x = std::min(bounds.max_x,
                              center.x + lease_rviz::kCorridorWidth / 2.0);
      bounds.max_y = std::min(bounds.max_y,
                              center.y + lease_rviz::kCorridorHalfLength);
    } else if (robot.phase == Phase::kMoveToWaypoint && robot.direct_delivery) {
      if (robot.destination.y >= lease_rviz::kCorridorHalfLength) {
        bounds.min_y = lease_rviz::kCorridorHalfLength;
      } else {
        bounds.max_y = -lease_rviz::kCorridorHalfLength;
      }
    }
    if (!lease_rviz::find_yield_target(
            {robot.x, robot.y}, robot.path[robot.path_cursor], robot.id,
            other_positions, robot.yield_target, &bounds)) return false;
    robot.yielding = true;
    robot.yield_pause_until = {};
    robot.blocked_since = {};
    robot.last_replan_at = {};
    return true;
  }

  void prepare_charger_route(Robot &robot) {
    robot.charger_index = nearest_charger(robot);
    robot.path.clear();
    robot.path_cursor = 0;
    robot.yielding = false;
    robot.yield_pause_until = {};
    robot.blocked_since = {};
    robot.last_replan_at = {};
    robot.blocked_by = 0;
  }

  bool plan_charger_approach_route(Robot &robot) {
    bool found = false;
    size_t shortest_path = std::numeric_limits<size_t>::max();
    Point best_target{};
    std::vector<Point> best_path;
    for (int y = 0; y < lease_rviz::kGridHeight; ++y) {
      for (int x = 0; x < lease_rviz::kGridWidth; ++x) {
        const Point candidate = lease_rviz::cell_center(x, y);
        if (!lease_rviz::is_in_charging_waiting_zone(
                robot.charger_index, candidate.x, candidate.y) ||
            !lease_rviz::cell_is_walkable(x, y)) {
          continue;
        }
        const bool clear_of_chargers = std::all_of(
            lease_rviz::kChargers.begin(), lease_rviz::kChargers.end(),
            [&candidate](const Point &other) {
              return std::hypot(candidate.x - other.x, candidate.y - other.y) >=
                     lease_rviz::kChargingWaitingMinRadius;
            });
        if (!clear_of_chargers) continue;
        std::vector<Point> candidate_path;
        if (!find_path({robot.x, robot.y}, candidate, robot.id, candidate_path,
                       true) ||
            candidate_path.size() >= shortest_path) {
          continue;
        }
        found = true;
        shortest_path = candidate_path.size();
        best_target = candidate;
        best_path = std::move(candidate_path);
      }
    }
    if (!found) return false;
    robot.charger_approach_target = best_target;
    robot.path = std::move(best_path);
    robot.path_cursor = robot.path.size() > 1 ? 1 : 0;
    robot.phase = Phase::kApproachCharger;
    return true;
  }

  PowerCommand take_power_command(size_t index) {
    std::lock_guard<std::mutex> lock(command_mutex_);
    const PowerCommand command = power_commands_[index];
    power_commands_[index] = PowerCommand::kNone;
    return command;
  }

  void power_down(Robot &robot, PowerState state) {
    robot.power_state = state;
    robot.powered = false;
    robot.yielding = false;
    robot.yield_pause_until = {};
    robot.blocked_since = {};
    robot.last_replan_at = {};
    robot.blocked_by = 0;
    if (robot.socket >= 0) {
      if (!report_status(robot)) {
        RCLCPP_WARN(get_logger(),
                    "robot %u could not report its offline state",
                    robot.id);
      }
      close_connection(robot);
    }
    robot.lease_id = 0;
    if (robot.phase == Phase::kAcquireCharger ||
        robot.phase == Phase::kApproachCharger ||
        robot.phase == Phase::kWaitingForCharger ||
        robot.phase == Phase::kMoveToCharger ||
        robot.phase == Phase::kCharging) {
      robot.phase = Phase::kAcquireCharger;
      prepare_charger_route(robot);
    } else if (robot.phase == Phase::kAcquireCorridor ||
               robot.phase == Phase::kCrossCorridor) {
      robot.phase = Phase::kAcquireCorridor;
    } else if (robot.battery < kLowBatteryPercent &&
               robot.phase == Phase::kMoveToWaypoint) {
      robot.phase = Phase::kAcquireCharger;
      prepare_charger_route(robot);
    }
    robot.seeking_charger = robot.battery < kLowBatteryPercent;
    robot.retry_at = Clock::now();
    robot.last_update = robot.retry_at;
  }

  void power_up(Robot &robot, bool rescue_reset) {
    robot.yielding = false;
    robot.yield_pause_until = {};
    robot.blocked_since = {};
    robot.last_replan_at = {};
    robot.blocked_by = 0;
    if (rescue_reset && robot.socket >= 0 && robot.lease_id != 0) {
      bool transport_ok = true;
      if (!release_lease(robot, transport_ok)) {
        RCLCPP_WARN(get_logger(),
                    "robot %u rescue reset could not release its lease",
                    robot.id);
        if (!transport_ok) close_connection(robot);
      }
    }
    if (rescue_reset) robot.battery = 100.0;
    if (robot.battery <= 0.0) {
      robot.power_state = PowerState::kDepleted;
      robot.powered = false;
      RCLCPP_WARN(get_logger(),
                  "robot %u has no battery; use rescue reset to restore it",
                  robot.id);
      return;
    }
    robot.power_state = PowerState::kOnline;
    robot.powered = true;
    robot.lease_id = 0;
    robot.seeking_charger = robot.battery < kLowBatteryPercent;
    if (rescue_reset) {
      if (!plan_random_trip(robot)) {
        RCLCPP_ERROR(get_logger(),
                     "robot %u could not plan a route after rescue reset",
                     robot.id);
      }
      robot.phase = Phase::kMoveToWaypoint;
    } else if (robot.seeking_charger) {
      robot.phase = Phase::kAcquireCharger;
      prepare_charger_route(robot);
    }
    robot.retry_at = Clock::now();
    robot.last_update = robot.retry_at;
  }

  bool drain_battery(Robot &robot, double rate, double elapsed) {
    if (rate <= 0.0 || elapsed <= 0.0) return false;
    robot.battery = std::max(0.0, robot.battery - rate * elapsed);
    if (robot.battery > 0.0) return false;
    power_down(robot, PowerState::kDepleted);
    RCLCPP_WARN(get_logger(), "robot %u battery depleted; robot is offline",
                robot.id);
    return true;
  }

  void process_power_command(Robot &robot, PowerCommand command) {
    if (command == PowerCommand::kPowerOff && robot.powered) {
      power_down(robot, PowerState::kManualOff);
      RCLCPP_INFO(get_logger(), "robot %u powered off manually", robot.id);
    } else if (command == PowerCommand::kReboot && !robot.powered) {
      power_up(robot, false);
      if (robot.powered) {
        RCLCPP_INFO(get_logger(), "robot %u rebooted", robot.id);
      }
    } else if (command == PowerCommand::kRescueReset) {
      power_up(robot, true);
      RCLCPP_INFO(get_logger(), "robot %u restored by rescue reset", robot.id);
    }
  }

  void lose_connection(Robot &robot, Clock::time_point now) {
    close_connection(robot);
    robot.lease_id = 0;
    robot.yielding = false;
    robot.yield_pause_until = {};
    robot.blocked_since = {};
    robot.last_replan_at = {};
    robot.blocked_by = 0;
    const bool charging_flow =
        robot.phase == Phase::kAcquireCharger ||
        robot.phase == Phase::kApproachCharger ||
        robot.phase == Phase::kMoveToCharger ||
        robot.phase == Phase::kWaitingForCharger ||
        robot.phase == Phase::kCharging;
    if (charging_flow) {
      robot.phase = Phase::kAcquireCharger;
      prepare_charger_route(robot);
    } else {
      if (robot.battery < kLowBatteryPercent) {
        robot.seeking_charger = true;
      }
      if (robot.phase == Phase::kCrossCorridor ||
          robot.phase == Phase::kAcquireCorridor) {
        robot.phase = Phase::kAcquireCorridor;
      }
    }
    robot.retry_at = now + std::chrono::seconds(1);
    robot.last_update = now;
    if (robot.last_warning == Clock::time_point{} ||
        now - robot.last_warning >= std::chrono::seconds(5)) {
      RCLCPP_WARN(get_logger(),
                  "robot %u lost its server connection; reconnecting",
                  robot.id);
      robot.last_warning = now;
    }
  }

  void run_robot(size_t index) {
    Robot &robot = robots_[index];
    while (!stopping_.load()) {
      auto now = Clock::now();
      process_power_command(robot, take_power_command(index));
      if (!robot.powered) {
        std::this_thread::sleep_for(kWorkerPeriod);
        continue;
      }
      if (robot.socket < 0 && !connect_and_authenticate(robot)) {
        if (robot.last_warning == Clock::time_point{} ||
            now - robot.last_warning >= std::chrono::seconds(5)) {
          RCLCPP_WARN(get_logger(),
                      "robot %u cannot connect/authenticate to the lease server",
                      robot.id);
          robot.last_warning = now;
        }
        std::this_thread::sleep_for(kWorkerPeriod);
        continue;
      }

      now = Clock::now();
      const double elapsed =
          std::chrono::duration<double>(now - robot.last_update).count();
      robot.last_update = now;

      if (robot.lease_id == 0 && robot.battery < kLowBatteryPercent &&
          (robot.phase == Phase::kMoveToWaypoint ||
           robot.phase == Phase::kAcquireCorridor ||
           robot.phase == Phase::kDelivering)) {
        robot.seeking_charger = true;
        robot.phase = Phase::kAcquireCharger;
        prepare_charger_route(robot);
        robot.retry_at = now;
        RCLCPP_INFO(get_logger(),
                    "robot %u battery low; interrupting patrol for charging",
                    robot.id);
      }

      if (robot.phase == Phase::kMoveToWaypoint) {
        if (drain_battery(robot, battery_drain_per_second_, elapsed)) {
          continue;
        }
        if (robot.battery < kLowBatteryPercent) {
          robot.seeking_charger = true;
          robot.phase = Phase::kAcquireCharger;
          prepare_charger_route(robot);
          robot.retry_at = now;
        } else if (robot.path_cursor <= robot.corridor_entry_cursor) {
          if (follow_path_through(robot, robot.corridor_entry_cursor, elapsed)) {
            robot.phase = Phase::kAcquireCorridor;
            robot.retry_at = now;
          }
        } else if (follow_path(robot, elapsed)) {
          RCLCPP_INFO(get_logger(),
                      "robot %u delivering to table %zu in zone %zu",
                      robot.id, robot.destination_table, robot.zone_index + 1);
          robot.phase = Phase::kDelivering;
          robot.delivery_until = now + kDeliveryDuration;
        }
      } else if (robot.phase == Phase::kDelivering) {
        if (drain_battery(robot, kIdleBatteryDrainPerSecond, elapsed)) {
          continue;
        }
        if (now >= robot.delivery_until) {
          if (plan_random_trip(robot)) {
            robot.phase = Phase::kMoveToWaypoint;
          } else {
            RCLCPP_ERROR(get_logger(),
                         "robot %u could not plan a route to a local table",
                         robot.id);
          }
        }
      } else if (robot.phase == Phase::kCrossCorridor) {
        if (drain_battery(robot, battery_drain_per_second_, elapsed)) {
          continue;
        }
        if (robot.battery < kLowBatteryPercent) robot.seeking_charger = true;
        if (follow_path_through(robot, robot.corridor_exit_cursor, elapsed)) {
          bool transport_ok = true;
          if (!release_lease(robot, transport_ok) && !transport_ok) {
            lose_connection(robot, now);
            continue;
          }
          RCLCPP_INFO(get_logger(),
                      "robot %u cleared corridor %u and released its lease",
                      robot.id, robot.corridor_index);
          if (robot.battery < kLowBatteryPercent) {
            robot.phase = Phase::kAcquireCharger;
            prepare_charger_route(robot);
            robot.retry_at = now;
          } else {
            robot.phase = Phase::kMoveToWaypoint;
          }
        }
      } else if (robot.phase == Phase::kAcquireCorridor) {
        if (drain_battery(robot, kIdleBatteryDrainPerSecond, elapsed)) {
          continue;
        }
        if (robot.battery < kLowBatteryPercent) {
          robot.seeking_charger = true;
          robot.phase = Phase::kAcquireCharger;
          prepare_charger_route(robot);
          robot.retry_at = now;
        }
      } else if (robot.phase == Phase::kApproachCharger) {
        if (!lease_rviz::is_in_charging_waiting_zone(
                robot.charger_index, robot.x, robot.y)) {
          const double drain_rate =
              robot.blocked_since == Clock::time_point{}
                  ? battery_drain_per_second_
                  : kIdleBatteryDrainPerSecond;
          if (drain_battery(robot, drain_rate, elapsed)) {
            continue;
          }
          (void)follow_path(robot, elapsed);
        }
        if (lease_rviz::is_in_charging_waiting_zone(
                robot.charger_index, robot.x, robot.y)) {
          robot.phase = Phase::kWaitingForCharger;
          robot.path.clear();
          robot.path_cursor = 0;
          robot.yielding = false;
          robot.yield_pause_until = {};
          robot.blocked_since = {};
          robot.last_replan_at = {};
          robot.retry_at = now;
          RCLCPP_INFO(get_logger(),
                      "robot %u entered charger %u waiting zone and is on standby",
                      robot.id, robot.charger_index);
        }
      } else if (robot.phase == Phase::kMoveToCharger) {
        const double drain_rate =
            robot.blocked_since == Clock::time_point{}
                ? battery_drain_per_second_
                : kIdleBatteryDrainPerSecond;
        if (drain_battery(robot, drain_rate, elapsed)) {
          continue;
        }
        if (follow_path(robot, elapsed)) {
          robot.phase = Phase::kCharging;
          RCLCPP_INFO(get_logger(), "robot %u arrived at charger %u",
                      robot.id, robot.charger_index);
        }
      } else if (robot.phase == Phase::kAcquireCharger) {
        if (drain_battery(robot, kIdleBatteryDrainPerSecond, elapsed)) {
          continue;
        }
      } else if (robot.phase == Phase::kWaitingForCharger) {
        robot.blocked_since = {};
        robot.last_replan_at = {};
      } else if (robot.phase == Phase::kCharging) {
        robot.battery = std::min(
            100.0, robot.battery + charge_rate_per_second_ * elapsed);
        if (robot.battery >= 100.0) {
          bool transport_ok = true;
          if (!release_lease(robot, transport_ok) && !transport_ok) {
            lose_connection(robot, now);
            continue;
          }
          if (plan_random_trip(robot)) {
            robot.seeking_charger = false;
            robot.phase = Phase::kMoveToWaypoint;
          } else {
            RCLCPP_ERROR(get_logger(),
                         "robot %u could not plan a post-charge route",
                         robot.id);
          }
          RCLCPP_INFO(get_logger(), "robot %u finished charging", robot.id);
        }
      }

      const bool blocked_on_charging_route =
          robot.phase == Phase::kApproachCharger ||
          robot.phase == Phase::kMoveToCharger;
      if (blocked_on_charging_route &&
          robot.blocked_since != Clock::time_point{} &&
          now - robot.blocked_since >= kChargerBlockedDelay) {
        bool transport_ok = true;
        if (!release_lease(robot, transport_ok) && !transport_ok) {
          lose_connection(robot, now);
          continue;
        }
        if (lease_rviz::is_in_charging_waiting_zone(
                robot.charger_index, robot.x, robot.y)) {
          robot.phase = Phase::kWaitingForCharger;
        } else {
          robot.phase = Phase::kAcquireCharger;
        }
        robot.retry_at = now + kChargerQueueRetryPeriod;
        RCLCPP_WARN(get_logger(),
                    "robot %u was blocked en route to charger %u; released its lease",
                    robot.id, robot.charger_index);
        robot.blocked_since = {};
        robot.last_replan_at = {};
        robot.yielding = false;
        robot.yield_pause_until = {};
      }

      if (!robot.yielding && robot.blocked_since != Clock::time_point{} &&
          now - robot.last_replan_at >= kBlockedReplanDelay) {
        if (replan_around_robots(robot)) {
          RCLCPP_DEBUG(get_logger(),
                       "robot %u replanned around nearby robots", robot.id);
        }
        robot.last_replan_at = now;
      }
      if (!robot.yielding && robot.blocked_since != Clock::time_point{} &&
          now - robot.blocked_since >=
              (robot.blocked_by != 0 && robot.id < robot.blocked_by
                   ? 2 * kYieldDelay
                   : kYieldDelay) &&
          (robot.phase == Phase::kMoveToWaypoint ||
           robot.phase == Phase::kCrossCorridor ||
           robot.phase == Phase::kApproachCharger ||
           robot.phase == Phase::kMoveToCharger)) {
        if (start_yield(robot)) {
          RCLCPP_INFO(get_logger(), "robot %u yielding to resolve congestion",
                      robot.id);
        } else {
          RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                               "robot %u has no safe yielding path", robot.id);
        }
      }

      if (robot.lease_id != 0 &&
          now - robot.last_renewal >= kRenewPeriod) {
        bool transport_ok = true;
        if (!renew_lease(robot, transport_ok)) {
          if (!transport_ok) {
            lose_connection(robot, now);
            continue;
          }
          const bool charging_flow =
              robot.phase == Phase::kMoveToCharger ||
              robot.phase == Phase::kCharging;
          robot.lease_id = 0;
          if (charging_flow) {
            robot.phase = Phase::kAcquireCharger;
            prepare_charger_route(robot);
          } else {
            if (robot.battery < kLowBatteryPercent) {
              robot.seeking_charger = true;
              robot.phase = Phase::kAcquireCharger;
              prepare_charger_route(robot);
            } else {
              robot.phase = Phase::kAcquireCorridor;
            }
          }
          robot.retry_at = now + kRetryPeriod;
        }
      }

      if (now >= robot.retry_at && robot.phase == Phase::kAcquireCharger) {
        if (lease_rviz::is_in_charging_waiting_zone(
                robot.charger_index, robot.x, robot.y)) {
          robot.phase = Phase::kWaitingForCharger;
          RCLCPP_INFO(get_logger(),
                      "robot %u entered charger %u waiting zone and is on standby",
                      robot.id, robot.charger_index);
        } else if (!plan_charger_approach_route(robot)) {
          RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                               "robot %u cannot reach charger %u waiting zone",
                               robot.id, robot.charger_index);
          robot.charger_index = static_cast<uint8_t>(
              lease_rviz::service_charger(
                  robot.zone_index,
                  robot.charger_index < lease_rviz::kServiceZoneCount ? 1 : 0));
          robot.retry_at = now + kRetryPeriod;
        }
      }

      if (now >= robot.retry_at &&
          (robot.phase == Phase::kAcquireCorridor ||
           robot.phase == Phase::kWaitingForCharger)) {
        const bool going_to_charger =
            robot.phase == Phase::kWaitingForCharger;
        const Point target = lease_rviz::kChargers[robot.charger_index];
        if (going_to_charger && !plan_path(robot, target, true)) {
          robot.retry_at = now + kChargerQueueRetryPeriod;
        } else {
          bool transport_ok = true;
          if (acquire_lease(robot,
                            going_to_charger ? kChargerType : kCorridorType,
                            transport_ok)) {
            if (going_to_charger) {
              robot.phase = Phase::kMoveToCharger;
              RCLCPP_INFO(get_logger(),
                          "robot %u acquired charger %u lease from its waiting zone",
                          robot.id, robot.charger_index);
            } else {
              robot.phase = Phase::kCrossCorridor;
              RCLCPP_INFO(get_logger(),
                          "robot %u acquired corridor %u lease at its entry",
                          robot.id, robot.corridor_index);
            }
          } else if (!transport_ok) {
            lose_connection(robot, now);
            continue;
          } else {
            robot.retry_at = now +
                (going_to_charger ? kChargerQueueRetryPeriod : kRetryPeriod);
          }
        }
      }

      if (now - robot.last_status >= kStatusPeriod) {
        if (!report_status(robot)) {
          lose_connection(robot, now);
          continue;
        }
        robot.last_status = now;
      }
      if (now - robot.last_heartbeat >= std::chrono::seconds(2)) {
        if (!heartbeat(robot)) {
          lose_connection(robot, now);
          continue;
        }
        robot.last_heartbeat = now;
      }

      std::this_thread::sleep_for(kWorkerPeriod);
    }

    if (robot.socket >= 0 && robot.lease_id != 0) {
      bool transport_ok = true;
      (void)release_lease(robot, transport_ok);
    }
    close_connection(robot);
  }

  std::string host_;
  std::string port_;
  std::string credentials_path_;
  int robot_count_{100};
  int first_robot_id_{101};
  double battery_drain_per_second_{0.2};
  std::mutex command_mutex_;
  std::vector<PowerCommand> power_commands_;
  double charge_rate_per_second_{10.0};
  double movement_speed_{0.8};
  mutable std::mutex position_mutex_;
  std::atomic_bool stopping_{false};
  std::vector<Robot> robots_;
  std::vector<std::thread> workers_;
  rclcpp::Subscription<std_msgs::msg::UInt32MultiArray>::SharedPtr
      power_subscription_;
};

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  try {
    rclcpp::spin(std::make_shared<LeaseRvizFleetSimulator>());
  } catch (const std::exception &error) {
    RCLCPP_FATAL(rclcpp::get_logger("lease_rviz_fleet_simulator"), "%s",
                 error.what());
    rclcpp::shutdown();
    return 1;
  }
  rclcpp::shutdown();
  return 0;
}
