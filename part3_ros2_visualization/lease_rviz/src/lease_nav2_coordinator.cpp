#include "lease/auth.h"
#include "lease/protocol.h"
#include "lease/socket.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

#include "geometry_msgs/msg/pose_with_covariance_stamped.hpp"
#include "nav2_msgs/action/navigate_to_pose.hpp"
#include "nav_msgs/msg/odometry.hpp"
#include "rclcpp/rclcpp.hpp"
#include "rclcpp_action/rclcpp_action.hpp"

namespace {
using NavigateToPose = nav2_msgs::action::NavigateToPose;
using ActionClient = rclcpp_action::Client<NavigateToPose>;
using GoalHandle = rclcpp_action::ClientGoalHandle<NavigateToPose>;

constexpr uint16_t kResponseFlag = 1u;
constexpr int kTimeoutMs = LS_DEFAULT_TIMEOUT_MS;
constexpr uint8_t kChargerType = 1;
constexpr uint8_t kCorridorType = 2;
constexpr uint16_t kLeaseTtlSeconds = 30;

enum class Phase {
  kAcquireCorridor,
  kNavigateTask,
  kAcquireCharger,
  kNavigateCharger,
  kCharging
};

struct Robot {
  uint32_t id{0};
  uint8_t resource_index{0};
  std::string name_space;
  double lane_y{0.0};
  double x{-2.0};
  double y{0.0};
  double battery{70.0};
  bool have_pose{false};
  bool outbound{true};
  uint64_t lease_id{0};
  Phase phase{Phase::kAcquireCorridor};
  bool goal_pending{false};
  bool nav_active{false};
  bool nav_finished{false};
  bool nav_succeeded{false};
  std::chrono::steady_clock::time_point retry_at{};
  std::chrono::steady_clock::time_point last_renewal{};
  std::chrono::steady_clock::time_point last_status{};
  std::chrono::steady_clock::time_point last_charge{};
  std::chrono::steady_clock::time_point last_initial_pose{};
  std::chrono::steady_clock::time_point last_battery_update{};
  ActionClient::SharedPtr action_client;
  GoalHandle::SharedPtr goal_handle;
  rclcpp::Subscription<geometry_msgs::msg::PoseWithCovarianceStamped>::SharedPtr
      pose_subscription;
  rclcpp::Publisher<geometry_msgs::msg::PoseWithCovarianceStamped>::SharedPtr
      initial_pose_publisher;
};

struct ServerReply {
  uint32_t status{LS_STATUS_INTERNAL};
  uint64_t lease_id{0};
};
}  // namespace

class LeaseNavCoordinator final : public rclcpp::Node {
 public:
  LeaseNavCoordinator() : Node("lease_nav2_coordinator") {
    host_ = declare_parameter<std::string>("host", "127.0.0.1");
    const int port = declare_parameter<int>("port", 17077);
    credentials_path_ = declare_parameter<std::string>(
        "credentials_file",
        std::getenv("LEASE_CREDENTIALS_FILE")
            ? std::getenv("LEASE_CREDENTIALS_FILE")
            : "");
    robot_count_ = declare_parameter<int>("robot_count", 2);
    first_robot_id_ = declare_parameter<int>("first_robot_id", 501);
    low_battery_percent_ = declare_parameter<double>("low_battery_percent", 30.0);
    const double initial_battery = declare_parameter<double>("initial_battery_percent", 55.0);
    battery_drain_per_second_ =
        declare_parameter<double>("battery_drain_percent_per_second", 0.35);
    charge_rate_per_second_ =
        declare_parameter<double>("charge_percent_per_second", 5.0);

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
    if (robot_count_ < 1 || robot_count_ > 4 || first_robot_id_ < 1 ||
        first_robot_id_ + robot_count_ - 1 > 512) {
      throw std::invalid_argument("robot_count must be 1..4 and IDs must be <= 512");
    }
    if (low_battery_percent_ <= 0.0 || low_battery_percent_ >= 100.0 ||
        initial_battery <= low_battery_percent_ || initial_battery > 100.0 ||
        battery_drain_per_second_ <= 0.0 || charge_rate_per_second_ <= 0.0) {
      throw std::invalid_argument("battery parameters are outside their valid range");
    }
    ls_credential *credentials = nullptr;
    size_t credential_count = 0;
    if (ls_load_credentials_file(credentials_path_.c_str(), &credentials,
                                 &credential_count) != 0) {
      throw std::runtime_error("could not load robot credentials");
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
    port_ = std::to_string(port);

    const auto now = std::chrono::steady_clock::now();
    robots_.reserve(static_cast<size_t>(robot_count_));
    for (int i = 0; i < robot_count_; ++i) {
      Robot robot;
      robot.id = static_cast<uint32_t>(first_robot_id_ + i);
      robot.resource_index = static_cast<uint8_t>(i);
      robot.name_space = "robot_" + std::to_string(robot.id);
      robot.lane_y = -0.5 + 0.6 * i;
      robot.y = robot.lane_y;
      robot.battery = initial_battery;
      robot.retry_at = now;
      robot.last_initial_pose = now - std::chrono::seconds(2);
      robot.last_battery_update = now;
      robot.action_client = rclcpp_action::create_client<NavigateToPose>(
          this, "/" + robot.name_space + "/navigate_to_pose");
      robot.pose_subscription =
          create_subscription<geometry_msgs::msg::PoseWithCovarianceStamped>(
              robot.name_space + "/amcl_pose", rclcpp::QoS(10),
              [this, id = robot.id](
                  geometry_msgs::msg::PoseWithCovarianceStamped::ConstSharedPtr pose) {
                Robot *state = find_robot(id);
                if (!state) return;
                state->x = pose->pose.pose.position.x;
                state->y = pose->pose.pose.position.y;
                state->have_pose = true;
              });
      robot.initial_pose_publisher =
          create_publisher<geometry_msgs::msg::PoseWithCovarianceStamped>(
              robot.name_space + "/initialpose", rclcpp::QoS(10));
      robots_.push_back(std::move(robot));
    }

    timer_ = create_wall_timer(std::chrono::milliseconds(500),
                               std::bind(&LeaseNavCoordinator::tick, this));
    RCLCPP_INFO(get_logger(),
                "Nav2 lease coordinator managing %d robots (IDs %d..%d)",
                robot_count_, first_robot_id_,
                first_robot_id_ + robot_count_ - 1);
  }

  ~LeaseNavCoordinator() override {
    for (Robot &robot : robots_) {
      if (robot.lease_id != 0) {
        release_lease(robot);
      }
    }
  }

 private:
  Robot *find_robot(uint32_t id) {
    const auto found = std::find_if(
        robots_.begin(), robots_.end(),
        [id](const Robot &robot) { return robot.id == id; });
    return found == robots_.end() ? nullptr : &*found;
  }

  bool transact(int socket, uint8_t opcode, uint32_t request_id,
                const uint8_t *body, uint32_t body_len, ls_packet &reply) {
    return ls_send_packet(socket, opcode, 0, request_id, body, body_len,
                          kTimeoutMs) == 0 &&
           ls_recv_packet(socket, &reply, kTimeoutMs) == 0 &&
           reply.opcode == opcode && (reply.flags & kResponseFlag) != 0 &&
           reply.request_id == request_id && reply.payload_len >= 4;
  }

  ServerReply server_request(uint32_t robot_id, uint8_t opcode,
                             const uint8_t *body, uint32_t body_len) {
    ServerReply result;
    const int socket = ls_connect_tcp(host_.c_str(), port_.c_str(), kTimeoutMs);
    if (socket < 0) return result;

    ls_credential credential{};
    const bool credential_loaded =
        ls_load_credential_for_id(credentials_path_.c_str(), robot_id,
                                  LS_PERMISSION_ROBOT_OPS, &credential) == 0;
    const bool authenticated =
        credential_loaded &&
        ls_client_authenticate(socket, &credential, kTimeoutMs) == 0;
    ls_clear_credential(&credential);
    bool ok = authenticated;
    ls_packet reply{};
    if (ok) {
      ok = transact(socket, opcode, 3, body, body_len, reply);
    }
    if (ok) {
      result.status = ls_get_u32(reply.payload);
      if (opcode == LS_OP_REQUEST_LEASE && reply.payload_len == 20) {
        result.lease_id = ls_get_u64(reply.payload + 4);
      }
    }
    ls_close_tcp(socket);
    return result;
  }

  void report_status(Robot &robot) {
    uint8_t body[16]{};
    ls_put_u32(body, robot.id);
    body[4] = static_cast<uint8_t>(
        std::clamp(std::lround(robot.battery), 0l, 100l));
    ls_put_f32(body + 8, static_cast<float>(robot.x));
    ls_put_f32(body + 12, static_cast<float>(robot.y));
    const ServerReply reply = server_request(
        robot.id, LS_OP_STATUS, body, sizeof(body));
    if (reply.status != LS_STATUS_OK) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                           "failed to publish robot %u status to lease server",
                           robot.id);
    }
  }

  bool acquire_lease(Robot &robot, uint8_t type) {
    uint8_t body[4]{};
    body[0] = type;
    body[1] = type == kCorridorType ? 0 : robot.resource_index;
    ls_put_u16(body + 2, kLeaseTtlSeconds);
    const ServerReply reply = server_request(
        robot.id, LS_OP_REQUEST_LEASE, body, sizeof(body));
    if (reply.status == LS_STATUS_OK && reply.lease_id != 0) {
      robot.lease_id = reply.lease_id;
      robot.last_renewal = std::chrono::steady_clock::now();
      return true;
    }
    if (reply.status != LS_STATUS_BUSY) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                           "robot %u could not acquire resource (status %u)",
                           robot.id, reply.status);
    }
    return false;
  }

  bool renew_lease(Robot &robot) {
    uint8_t body[10]{};
    ls_put_u64(body, robot.lease_id);
    ls_put_u16(body + 8, kLeaseTtlSeconds);
    const ServerReply reply = server_request(
        robot.id, LS_OP_RENEW_LEASE, body, sizeof(body));
    if (reply.status == LS_STATUS_OK) {
      robot.last_renewal = std::chrono::steady_clock::now();
      return true;
    }
    return false;
  }

  void release_lease(Robot &robot) {
    if (robot.lease_id == 0) return;
    uint8_t body[8];
    ls_put_u64(body, robot.lease_id);
    const ServerReply reply = server_request(
        robot.id, LS_OP_RELEASE_LEASE, body, sizeof(body));
    if (reply.status != LS_STATUS_OK) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                           "robot %u lease release failed (status %u)",
                           robot.id, reply.status);
    }
    robot.lease_id = 0;
  }

  void publish_initial_pose(Robot &robot) {
    geometry_msgs::msg::PoseWithCovarianceStamped pose;
    pose.header.frame_id = "map";
    pose.pose.pose.position.x = -2.0;
    pose.pose.pose.position.y = robot.lane_y;
    pose.pose.pose.orientation.w = 1.0;
    pose.pose.covariance[0] = 0.25;
    pose.pose.covariance[7] = 0.25;
    pose.pose.covariance[35] = 0.0685;
    robot.initial_pose_publisher->publish(pose);
    robot.last_initial_pose = std::chrono::steady_clock::now();
  }

  void send_goal(Robot &robot, double x, double y, Phase phase) {
    if (!robot.action_client->action_server_is_ready()) {
      robot.retry_at = std::chrono::steady_clock::now() +
                       std::chrono::seconds(2);
      release_lease(robot);
      return;
    }

    NavigateToPose::Goal goal;
    goal.pose.header.frame_id = "map";
    goal.pose.pose.position.x = x;
    goal.pose.pose.position.y = y;
    goal.pose.pose.orientation.w = 1.0;

    robot.phase = phase;
    robot.goal_pending = true;
    robot.nav_active = false;
    robot.nav_finished = false;
    robot.nav_succeeded = false;

    ActionClient::SendGoalOptions options;
    options.goal_response_callback =
        [this, id = robot.id](GoalHandle::SharedPtr handle) {
          Robot *state = find_robot(id);
          if (!state) return;
          state->goal_pending = false;
          if (!handle) {
            state->nav_finished = true;
            state->nav_succeeded = false;
            RCLCPP_WARN(get_logger(), "Nav2 rejected goal for robot %u", id);
            return;
          }
          state->goal_handle = std::move(handle);
          state->nav_active = true;
        };
    options.result_callback =
        [this, id = robot.id](const GoalHandle::WrappedResult &result) {
          Robot *state = find_robot(id);
          if (!state) return;
          state->nav_active = false;
          state->goal_pending = false;
          state->nav_finished = true;
          state->nav_succeeded =
              result.code == rclcpp_action::ResultCode::SUCCEEDED;
          state->goal_handle.reset();
          if (!state->nav_succeeded) {
            RCLCPP_WARN(get_logger(), "Nav2 goal failed for robot %u", id);
          }
        };
    robot.action_client->async_send_goal(goal, options);
  }

  void start_task_navigation(Robot &robot) {
    if (!acquire_lease(robot, kCorridorType)) {
      robot.retry_at = std::chrono::steady_clock::now() +
                       std::chrono::seconds(1);
      return;
    }
    const double target_x = robot.outbound ? 2.0 : -2.0;
    send_goal(robot, target_x, robot.lane_y, Phase::kNavigateTask);
  }

  void start_charging_navigation(Robot &robot) {
    if (!acquire_lease(robot, kChargerType)) {
      robot.retry_at = std::chrono::steady_clock::now() +
                       std::chrono::seconds(1);
      return;
    }
    const double charger_x = -2.8 + 0.8 * robot.resource_index;
    send_goal(robot, charger_x, 2.0, Phase::kNavigateCharger);
  }

  void update_battery(
      Robot &robot, std::chrono::steady_clock::time_point now_steady) {
    const double elapsed =
        std::chrono::duration<double>(now_steady - robot.last_battery_update).count();
    robot.last_battery_update = now_steady;
    if (robot.nav_active || robot.goal_pending) {
      robot.battery = std::max(
          0.0, robot.battery - battery_drain_per_second_ * elapsed);
    } else if (robot.phase == Phase::kCharging) {
      robot.battery = std::min(
          100.0, robot.battery + charge_rate_per_second_ * elapsed);
    }
  }

  void tick_robot(
      Robot &robot, std::chrono::steady_clock::time_point now_steady) {
    update_battery(robot, now_steady);
    if (!robot.have_pose) {
      if (now_steady - robot.last_initial_pose >= std::chrono::seconds(2)) {
        publish_initial_pose(robot);
      }
      return;
    }

    if (now_steady - robot.last_status >= std::chrono::seconds(1)) {
      report_status(robot);
      robot.last_status = now_steady;
    }

    if (robot.phase == Phase::kNavigateTask ||
        robot.phase == Phase::kNavigateCharger) {
      if (robot.nav_finished) {
        const bool was_charging_route =
            robot.phase == Phase::kNavigateCharger;
        const bool succeeded = robot.nav_succeeded;
        if (!(was_charging_route && succeeded)) {
          release_lease(robot);
        }
        robot.nav_finished = false;
        robot.retry_at = now_steady +
                         std::chrono::seconds(succeeded ? 1 : 3);
        if (was_charging_route && succeeded) {
          robot.phase = Phase::kCharging;
          robot.last_charge = now_steady;
          RCLCPP_INFO(get_logger(), "robot %u reached its charger", robot.id);
        } else if (was_charging_route) {
          robot.phase = Phase::kAcquireCharger;
        } else if (succeeded) {
          robot.outbound = !robot.outbound;
          robot.phase = robot.battery <= low_battery_percent_
                            ? Phase::kAcquireCharger
                            : Phase::kAcquireCorridor;
        } else {
          robot.phase = Phase::kAcquireCorridor;
        }
      } else if (now_steady - robot.last_renewal >= std::chrono::seconds(10)) {
        if (!renew_lease(robot)) {
          if (robot.goal_handle) {
            robot.action_client->async_cancel_goal(robot.goal_handle);
          }
          release_lease(robot);
          robot.phase = robot.phase == Phase::kNavigateCharger
                            ? Phase::kAcquireCharger
                            : Phase::kAcquireCorridor;
          robot.nav_active = false;
          robot.goal_pending = false;
          robot.retry_at = now_steady + std::chrono::seconds(2);
          RCLCPP_WARN(get_logger(),
                      "robot %u lost its lease; cancelling navigation",
                      robot.id);
        }
      }
      return;
    }

    if (robot.phase == Phase::kCharging) {
      if (robot.battery >= 100.0) {
        release_lease(robot);
        robot.phase = Phase::kAcquireCorridor;
        robot.retry_at = now_steady + std::chrono::seconds(1);
        RCLCPP_INFO(get_logger(), "robot %u finished charging", robot.id);
      } else if (now_steady - robot.last_renewal >= std::chrono::seconds(10) &&
                 !renew_lease(robot)) {
        release_lease(robot);
        robot.phase = Phase::kAcquireCharger;
        robot.retry_at = now_steady + std::chrono::seconds(1);
      }
      return;
    }

    if (now_steady < robot.retry_at ||
        !robot.action_client->action_server_is_ready()) {
      return;
    }
    if (robot.phase == Phase::kAcquireCharger ||
        robot.battery <= low_battery_percent_) {
      robot.phase = Phase::kAcquireCharger;
      start_charging_navigation(robot);
    } else {
      robot.phase = Phase::kAcquireCorridor;
      start_task_navigation(robot);
    }
  }

  void tick() {
    const auto now_steady = std::chrono::steady_clock::now();
    for (Robot &robot : robots_) {
      tick_robot(robot, now_steady);
    }
  }

  std::string host_;
  std::string port_;
  std::string credentials_path_;
  int robot_count_{2};
  int first_robot_id_{501};
  double low_battery_percent_{30.0};
  double battery_drain_per_second_{0.35};
  double charge_rate_per_second_{5.0};
  std::vector<Robot> robots_;
  rclcpp::TimerBase::SharedPtr timer_;
};

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  try {
    rclcpp::spin(std::make_shared<LeaseNavCoordinator>());
  } catch (const std::exception &error) {
    RCLCPP_FATAL(rclcpp::get_logger("lease_nav2_coordinator"), "%s",
                 error.what());
    rclcpp::shutdown();
    return 1;
  }
  rclcpp::shutdown();
  return 0;
}
