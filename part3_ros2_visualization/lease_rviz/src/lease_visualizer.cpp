#include "lease/auth.h"
#include "lease/protocol.h"
#include "lease/socket.h"
#include "lease_rviz/fleet_map.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

#include "geometry_msgs/msg/point.hpp"
#include "rclcpp/rclcpp.hpp"
#include "std_msgs/msg/color_rgba.hpp"
#include "visualization_msgs/msg/marker.hpp"
#include "visualization_msgs/msg/marker_array.hpp"

namespace {
constexpr uint32_t kVisualizerId = 0xfffffffeu;
constexpr uint16_t kResponseFlag = 1u;
constexpr int kTimeoutMs = LS_DEFAULT_TIMEOUT_MS;
constexpr lease_rviz::Point kDemoCharger{-4.2, 12.7};
constexpr lease_rviz::Point kDemoCorridor{4.2, 12.7};

struct Robot {
  uint32_t id;
  uint8_t battery;
  uint8_t flags;
  uint8_t resource_type;
  uint8_t resource_index;
  float x;
  float y;
  uint64_t lease_id;
  uint64_t expiry_ms;
};

struct Resource {
  uint8_t type;
  uint8_t index;
  bool occupied;
  uint32_t owner;
  uint64_t remaining_ms;
};

std_msgs::msg::ColorRGBA color(float red, float green, float blue, float alpha = 1.0f) {
  std_msgs::msg::ColorRGBA result;
  result.r = red;
  result.g = green;
  result.b = blue;
  result.a = alpha;
  return result;
}
}  // namespace

class LeaseVisualizer final : public rclcpp::Node {
 public:
  LeaseVisualizer() : Node("lease_visualizer") {
    host_ = declare_parameter<std::string>("host", "127.0.0.1");
    const int port = declare_parameter<int>("port", 17077);
    if (port < 1 || port > 65535) {
      throw std::invalid_argument("port must be between 1 and 65535");
    }
    port_ = std::to_string(port);
    credentials_path_ = declare_parameter<std::string>(
        "credentials_file",
        std::getenv("LEASE_CREDENTIALS_FILE")
            ? std::getenv("LEASE_CREDENTIALS_FILE")
            : "");
    if (credentials_path_.empty()) {
      throw std::invalid_argument(
          "credentials_file or LEASE_CREDENTIALS_FILE is required");
    }
    const char *tls_ca_path = std::getenv("LEASE_TLS_CA");
    if (!tls_ca_path || !*tls_ca_path) {
      throw std::invalid_argument("LEASE_TLS_CA is required for TLS 1.3");
    }
    int period_ms = declare_parameter<int>("poll_period_ms", 500);
    if (period_ms < 100) {
      throw std::invalid_argument("poll_period_ms must be >= 100");
    }
    publisher_ = create_publisher<visualization_msgs::msg::MarkerArray>(
        "lease_markers", rclcpp::QoS(10));
    timer_ = create_wall_timer(std::chrono::milliseconds(period_ms),
                               std::bind(&LeaseVisualizer::poll_and_publish, this));
    RCLCPP_INFO(get_logger(), "RViz marker publisher ready on lease_markers");
  }

 private:
  bool exchange(uint8_t opcode, uint32_t request_id, const uint8_t *body,
                uint32_t body_len, ls_packet &reply) {
    return ls_send_packet(socket_, opcode, 0, request_id, body, body_len, kTimeoutMs) == 0 &&
           ls_recv_packet(socket_, &reply, kTimeoutMs) == 0 &&
           reply.opcode == opcode && (reply.flags & kResponseFlag) != 0 &&
           reply.request_id == request_id && reply.payload_len >= 4 &&
           ls_get_u32(reply.payload) == LS_STATUS_OK;
  }

  bool get_snapshot(std::vector<Robot> &robots, std::vector<Resource> &resources) {
    socket_ = ls_connect_tcp(host_.c_str(), port_.c_str(), kTimeoutMs);
    if (socket_ < 0) return false;
    bool ok = false;
    ls_credential credential{};
    const bool credential_loaded =
        ls_load_credential_for_id(credentials_path_.c_str(), kVisualizerId,
                                  LS_PERMISSION_SYSINFO, &credential) == 0;
    const bool authenticated =
        credential_loaded &&
        ls_client_authenticate(socket_, &credential, kTimeoutMs) == 0;
    ls_clear_credential(&credential);
    if (!authenticated) {
      close_socket();
      return false;
    }
    ls_packet reply{};
    if (!exchange(LS_OP_GET_SYSINFO, 3, nullptr, 0, reply) ||
        reply.payload_len < 20) {
      close_socket();
      return false;
    }
    const uint32_t robot_count = ls_get_u32(reply.payload + 4);
    const uint32_t resource_count = ls_get_u32(reply.payload + 8);
    const uint64_t expected = 20ull + static_cast<uint64_t>(robot_count) * 32ull +
                              static_cast<uint64_t>(resource_count) * 16ull;
    if (expected != reply.payload_len || robot_count > 512 ||
        resource_count != LS_RESOURCE_COUNT) {
      close_socket();
      return false;
    }
    size_t cursor = 20;
    robots.reserve(robot_count);
    for (uint32_t i = 0; i < robot_count; ++i, cursor += 32) {
      robots.push_back(Robot{
          ls_get_u32(reply.payload + cursor),
          reply.payload[cursor + 4],
          reply.payload[cursor + 5],
          reply.payload[cursor + 6],
          reply.payload[cursor + 7],
          ls_get_f32(reply.payload + cursor + 8),
          ls_get_f32(reply.payload + cursor + 12),
          ls_get_u64(reply.payload + cursor + 16),
          ls_get_u64(reply.payload + cursor + 24)});
    }
    resources.reserve(resource_count);
    for (uint32_t i = 0; i < resource_count; ++i, cursor += 16) {
      resources.push_back(Resource{
          reply.payload[cursor],
          reply.payload[cursor + 1],
          reply.payload[cursor + 2] != 0,
          ls_get_u32(reply.payload + cursor + 4),
          ls_get_u64(reply.payload + cursor + 8)});
    }
    ok = true;
    close_socket();
    return ok;
  }

  void close_socket() {
    if (socket_ >= 0) {
      ls_close_tcp(socket_);
      socket_ = -1;
    }
  }

  visualization_msgs::msg::Marker make_marker(
      int id, const std::string &name_space, int type, double x, double y,
      double z, double sx, double sy, double sz,
      const std_msgs::msg::ColorRGBA &marker_color, const std::string &text = "") {
    visualization_msgs::msg::Marker marker;
    marker.header.frame_id = "map";
    marker.header.stamp = now();
    marker.ns = name_space;
    marker.id = id;
    marker.type = type;
    marker.action = visualization_msgs::msg::Marker::ADD;
    marker.pose.position.x = x;
    marker.pose.position.y = y;
    marker.pose.position.z = z;
    marker.pose.orientation.w = 1.0;
    marker.scale.x = sx;
    marker.scale.y = sy;
    marker.scale.z = sz;
    marker.color = marker_color;
    marker.text = text;
    marker.lifetime = rclcpp::Duration::from_seconds(1.5);
    return marker;
  }

  void poll_and_publish() {
    std::vector<Robot> robots;
    std::vector<Resource> resources;
    if (!get_snapshot(robots, resources)) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                           "cannot fetch server snapshot (server/auth/CRC/timeout)");
      return;
    }
    visualization_msgs::msg::MarkerArray array;
    visualization_msgs::msg::Marker clear;
    clear.action = visualization_msgs::msg::Marker::DELETEALL;
    array.markers.push_back(clear);

    array.markers.push_back(make_marker(
        0, "map_floor", visualization_msgs::msg::Marker::CUBE, 0.0, 0.0,
        -0.13, lease_rviz::kMapMaxX - lease_rviz::kMapMinX,
        lease_rviz::kMapMaxY - lease_rviz::kMapMinY, 0.2,
        color(0.19f, 0.21f, 0.24f)));

    visualization_msgs::msg::Marker grid;
    grid.header.frame_id = "map";
    grid.header.stamp = now();
    grid.ns = "map_grid";
    grid.id = 0;
    grid.type = visualization_msgs::msg::Marker::LINE_LIST;
    grid.action = visualization_msgs::msg::Marker::ADD;
    grid.pose.orientation.w = 1.0;
    grid.scale.x = 0.015;
    grid.color = color(0.42f, 0.45f, 0.48f, 0.75f);
    for (int x = static_cast<int>(lease_rviz::kMapMinX);
         x <= static_cast<int>(lease_rviz::kMapMaxX); ++x) {
      geometry_msgs::msg::Point start;
      start.x = x;
      start.y = lease_rviz::kMapMinY;
      start.z = -0.02;
      geometry_msgs::msg::Point end = start;
      end.y = lease_rviz::kMapMaxY;
      grid.points.push_back(start);
      grid.points.push_back(end);
    }
    for (int y = static_cast<int>(lease_rviz::kMapMinY);
         y <= static_cast<int>(lease_rviz::kMapMaxY); ++y) {
      geometry_msgs::msg::Point start;
      start.x = lease_rviz::kMapMinX;
      start.y = y;
      start.z = -0.02;
      geometry_msgs::msg::Point end = start;
      end.x = lease_rviz::kMapMaxX;
      grid.points.push_back(start);
      grid.points.push_back(end);
    }
    array.markers.push_back(std::move(grid));

    visualization_msgs::msg::Marker zone_boundaries;
    zone_boundaries.header.frame_id = "map";
    zone_boundaries.header.stamp = now();
    zone_boundaries.ns = "service_zone_boundaries";
    zone_boundaries.id = 0;
    zone_boundaries.type = visualization_msgs::msg::Marker::LINE_LIST;
    zone_boundaries.action = visualization_msgs::msg::Marker::ADD;
    zone_boundaries.pose.orientation.w = 1.0;
    zone_boundaries.scale.x = 0.035;
    zone_boundaries.color = color(0.82f, 0.55f, 0.94f, 0.85f);
    for (std::size_t i = 0; i < lease_rviz::kServiceZoneCount; ++i) {
      if (i > 0) {
        geometry_msgs::msg::Point start;
        start.x = lease_rviz::kServiceZoneEdges[i];
        start.y = lease_rviz::kMapMinY;
        start.z = 0.025;
        geometry_msgs::msg::Point end = start;
        end.y = lease_rviz::kMapMaxY;
        zone_boundaries.points.push_back(start);
        zone_boundaries.points.push_back(end);
      }
      const auto bounds = lease_rviz::service_zone(i);
      array.markers.push_back(make_marker(
          static_cast<int>(i), "service_zone_labels",
          visualization_msgs::msg::Marker::TEXT_VIEW_FACING,
          (bounds.min_x + bounds.max_x) / 2.0, 7.8, 0.18,
          0.0, 0.0, 0.36, color(0.90f, 0.72f, 1.0f),
          "Service Area " + std::to_string(i + 1)));
    }
    array.markers.push_back(std::move(zone_boundaries));

    const std::array<std::array<double, 5>, 5> walls{{
        {{lease_rviz::kMapMinX, -5.5, 0.15, 9.0, 0.18}},
        {{lease_rviz::kMapMinX, 5.5, 0.15, 9.0, 0.18}},
        {{lease_rviz::kMapMaxX, 0.0,
          0.15, lease_rviz::kMapMaxY - lease_rviz::kMapMinY, 0.18}},
        {{0.0, lease_rviz::kMapMinY,
          lease_rviz::kMapMaxX - lease_rviz::kMapMinX, 0.15, 0.18}},
        {{0.0, lease_rviz::kMapMaxY,
          lease_rviz::kMapMaxX - lease_rviz::kMapMinX, 0.15, 0.18}},
    }};
    for (size_t i = 0; i < walls.size(); ++i) {
      const auto &wall = walls[i];
      array.markers.push_back(make_marker(
          static_cast<int>(i), "map_walls",
          visualization_msgs::msg::Marker::CUBE, wall[0], wall[1], 0.06,
          wall[2], wall[3], wall[4], color(0.60f, 0.62f, 0.64f)));
    }
    array.markers.push_back(make_marker(
        0, "restaurant_entry_frame", visualization_msgs::msg::Marker::CUBE,
        lease_rviz::kMapMinX, -0.88, 0.85, 0.18, 0.16, 1.7,
        color(0.15f, 0.75f, 0.82f)));
    array.markers.push_back(make_marker(
        1, "restaurant_entry_frame", visualization_msgs::msg::Marker::CUBE,
        lease_rviz::kMapMinX, 0.88, 0.85, 0.18, 0.16, 1.7,
        color(0.15f, 0.75f, 0.82f)));

    for (size_t i = 0; i + 1 < lease_rviz::kCorridors.size(); ++i) {
      const double center_x =
          (lease_rviz::kCorridors[i].x + lease_rviz::kCorridors[i + 1].x) / 2.0;
      array.markers.push_back(make_marker(
          static_cast<int>(i), "restaurant_zones",
          visualization_msgs::msg::Marker::CUBE, center_x, 0.0, -0.012,
          2.7, 16.0, 0.015, color(0.72f, 0.48f, 0.24f, 0.18f)));
      array.markers.push_back(make_marker(
          static_cast<int>(i), "restaurant_zone_labels",
          visualization_msgs::msg::Marker::TEXT_VIEW_FACING,
          center_x, 0.0, 0.08, 0.0, 0.0, 0.24,
          color(1.0f, 0.94f, 0.82f), "Dining Area"));
    }

    visualization_msgs::msg::Marker corridor_lines;
    corridor_lines.header.frame_id = "map";
    corridor_lines.header.stamp = now();
    corridor_lines.ns = "critical_corridor_markings";
    corridor_lines.id = 0;
    corridor_lines.type = visualization_msgs::msg::Marker::LINE_LIST;
    corridor_lines.action = visualization_msgs::msg::Marker::ADD;
    corridor_lines.pose.orientation.w = 1.0;
    corridor_lines.scale.x = 0.045;
    corridor_lines.color = color(1.0f, 0.82f, 0.18f, 0.95f);
    for (size_t i = 0; i < lease_rviz::kCorridors.size(); ++i) {
      const double lane_x = lease_rviz::kCorridors[i].x;
      for (double y = -9.0; y < 9.0; y += 1.0) {
        geometry_msgs::msg::Point start;
        start.x = lane_x;
        start.y = y;
        start.z = 0.012;
        geometry_msgs::msg::Point end = start;
        end.y += 0.55;
        corridor_lines.points.push_back(start);
        corridor_lines.points.push_back(end);
      }
      array.markers.push_back(make_marker(
          static_cast<int>(i), "critical_corridor_lanes",
          visualization_msgs::msg::Marker::CUBE, lane_x, 0.0, -0.018,
          lease_rviz::kCorridorWidth, 18.4, 0.02,
          color(0.04f, 0.46f, 0.82f, 0.26f)));
      array.markers.push_back(make_marker(
          static_cast<int>(i), "critical_corridor_labels",
          visualization_msgs::msg::Marker::TEXT_VIEW_FACING, lane_x, 0.0,
          0.16, 0.0, 0.0, 0.28, color(1.0f, 0.90f, 0.45f),
          "Critical Corridor " + std::to_string(i) + "  •  Priority Access"));
    }
    array.markers.push_back(std::move(corridor_lines));

    array.markers.push_back(make_marker(
        0, "restaurant_entry_label",
        visualization_msgs::msg::Marker::TEXT_VIEW_FACING,
        lease_rviz::kMapMinX + 1.2, 0.0, 0.2,
        0.0, 0.0, 0.22, color(0.70f, 0.96f, 1.0f), "Entrance"));

    for (size_t i = 0; i < lease_rviz::kObstacles.size(); ++i) {
      const auto &obstacle = lease_rviz::kObstacles[i];
      array.markers.push_back(make_marker(
          static_cast<int>(i), "map_obstacles",
          visualization_msgs::msg::Marker::CUBE,
          (obstacle.min_x + obstacle.max_x) * 0.5,
          (obstacle.min_y + obstacle.max_y) * 0.5, 0.22,
          obstacle.max_x - obstacle.min_x,
          obstacle.max_y - obstacle.min_y, 0.44,
          color(0.38f, 0.40f, 0.43f)));
    }
    for (size_t i = 0; i < lease_rviz::kDiningTableCenters.size(); ++i) {
      const lease_rviz::Point center = lease_rviz::kDiningTableCenters[i];
      array.markers.push_back(make_marker(
          static_cast<int>(i), "restaurant_tabletops",
          visualization_msgs::msg::Marker::CUBE, center.x, center.y, 0.50,
          lease_rviz::kTableHalfWidth * 2.0,
          lease_rviz::kTableHalfHeight * 2.0, 0.12,
          color(0.48f, 0.27f, 0.13f)));
      for (size_t leg = 0; leg < 4; ++leg) {
        const double offset_x = leg % 2 == 0 ? -0.38 : 0.38;
        const double offset_y = leg < 2 ? -0.27 : 0.27;
        array.markers.push_back(make_marker(
            static_cast<int>(i * 4 + leg), "restaurant_table_legs",
            visualization_msgs::msg::Marker::CUBE,
            center.x + offset_x, center.y + offset_y, 0.25,
            0.08, 0.08, 0.45, color(0.30f, 0.18f, 0.10f)));
      }
      for (size_t chair = 0; chair < 4; ++chair) {
        const lease_rviz::Point seat = lease_rviz::dining_chair(i, chair);
        array.markers.push_back(make_marker(
            static_cast<int>(i * 4 + chair), "restaurant_chairs",
            visualization_msgs::msg::Marker::CYLINDER,
            seat.x, seat.y, 0.30, lease_rviz::kChairRadius * 2.0,
            lease_rviz::kChairRadius * 2.0, 0.12,
            color(0.18f, 0.34f, 0.42f)));
      }
    }

    constexpr int kCircleSegments = 48;
    constexpr double kTwoPi = 6.283185307179586;
    for (size_t i = 0; i < lease_rviz::kChargers.size(); ++i) {
      const auto &charger = lease_rviz::kChargers[i];
      auto zone = make_marker(
          static_cast<int>(i), "charging_waiting_zone",
          visualization_msgs::msg::Marker::TRIANGLE_LIST,
          charger.x, charger.y, 0.01, 1.0, 1.0, 1.0,
          color(0.08f, 0.52f, 0.95f, 0.45f));
      auto border = make_marker(
          static_cast<int>(i), "charging_waiting_zone_border",
          visualization_msgs::msg::Marker::LINE_STRIP,
          charger.x, charger.y, 0.02, 0.05, 0.0, 0.0,
          color(0.36f, 0.82f, 1.0f));
      const auto point_at = [](double radius, double angle) {
        geometry_msgs::msg::Point point;
        point.x = radius * std::cos(angle);
        point.y = radius * std::sin(angle);
        return point;
      };
      for (int segment = 0; segment < kCircleSegments; ++segment) {
        const double a = kTwoPi * segment / kCircleSegments;
        const double b = kTwoPi * (segment + 1) / kCircleSegments;
        const auto inner_a = point_at(lease_rviz::kChargingWaitingMinRadius, a);
        const auto inner_b = point_at(lease_rviz::kChargingWaitingMinRadius, b);
        const auto outer_a = point_at(lease_rviz::kChargingWaitingMaxRadius, a);
        const auto outer_b = point_at(lease_rviz::kChargingWaitingMaxRadius, b);
        zone.points.insert(zone.points.end(),
                           {inner_a, outer_a, outer_b, inner_a, outer_b, inner_b});
        border.points.push_back(outer_a);
      }
      border.points.push_back(point_at(lease_rviz::kChargingWaitingMaxRadius, 0));
      array.markers.push_back(std::move(zone));
      array.markers.push_back(std::move(border));
      array.markers.push_back(make_marker(
          static_cast<int>(i), "charging_waiting_zone_label",
          visualization_msgs::msg::Marker::TEXT_VIEW_FACING,
          charger.x, charger.y, 0.35, 0.0, 0.0, 0.16,
          color(0.92f, 0.97f, 1.0f), "Charging Queue " + std::to_string(i)));
    }

    array.markers.push_back(make_marker(
        0, "demo_area", visualization_msgs::msg::Marker::CUBE,
        0.0, 12.7, -0.10, 14.0, 5.0, 0.12, color(0.16f, 0.25f, 0.28f)));
    array.markers.push_back(make_marker(
        0, "demo_area_label", visualization_msgs::msg::Marker::TEXT_VIEW_FACING,
        0.0, 15.1, 0.6, 0.0, 0.0, 0.40, color(0.75f, 0.98f, 0.88f),
        "DEMO ONLY - ROBOT 512"));

    for (const Resource &resource : resources) {
      const bool charger = resource.type == 1;
      const bool demo = charger ? resource.index == LS_DEMO_CHARGER_INDEX
                                : resource.index == LS_DEMO_CORRIDOR_INDEX;
      const lease_rviz::Point point = demo
          ? (charger ? kDemoCharger : kDemoCorridor)
          : charger
              ? lease_rviz::kChargers[resource.index % lease_rviz::kChargerCount]
              : lease_rviz::kCorridors[resource.index % lease_rviz::kCorridorCount];
      const std::string label = std::string(demo ? "DEMO " : "") +
          (charger ? "charger-" : "corridor-");
      const size_t capacity = demo ? 1u : LS_CORRIDOR_CAPACITY;
      const int marker_type = charger ? visualization_msgs::msg::Marker::CYLINDER
                                      : visualization_msgs::msg::Marker::CUBE;
      const auto occupants = static_cast<std::size_t>(std::count_if(
          robots.begin(), robots.end(), [&resource](const Robot &robot) {
            return (robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) != 0 &&
                   robot.resource_type == resource.type &&
                   robot.resource_index == resource.index;
          }));
      const auto resource_color = charger
          ? (resource.occupied ? color(0.95f, 0.20f, 0.12f)
                               : color(0.15f, 0.75f, 0.35f))
          : (occupants >= capacity
                 ? color(0.95f, 0.20f, 0.12f)
                 : (occupants > 0 ? color(1.0f, 0.65f, 0.10f)
                                  : color(0.08f, 0.86f, 1.0f)));
      array.markers.push_back(make_marker(
          resource.type * 100 + resource.index, "resources", marker_type,
          point.x, point.y, charger ? 0.10 : 0.06,
          charger ? (demo ? 1.0 : 0.62) : lease_rviz::kCorridorWidth,
          charger ? (demo ? 1.0 : 0.62) : lease_rviz::kCorridorHalfLength * 2.0,
          charger ? 0.18 : 0.24,
          resource_color));
      if (!charger || resource.occupied || demo) {
        const std::string text = !charger
            ? label + std::to_string(resource.index) + " " +
                  std::to_string(occupants) + "/" +
                  std::to_string(capacity)
            : label + std::to_string(resource.index) +
                  (resource.occupied
                       ? " <- robot " + std::to_string(resource.owner) +
                             " (" + std::to_string(resource.remaining_ms / 1000) + "s)"
                       : " FREE");
        array.markers.push_back(make_marker(
            resource.type * 100 + resource.index, "resource_labels",
            visualization_msgs::msg::Marker::TEXT_VIEW_FACING,
            point.x, point.y, 0.62, 0.0, 0.0, demo ? 0.34 : 0.16,
            color(1.0f, 1.0f, 1.0f), text));
      }
    }

    const double robot_marker_size = robots.size() >= 20 ? 0.24 : 0.34;
    const double robot_label_size = robots.size() >= 20 ? 0.14 : 0.18;
    for (const Robot &robot : robots) {
      if (robot.id == LS_DEMO_ROBOT_ID ||
          (robot.id >= LS_DEMO_TEST_ID_FIRST && robot.id <= LS_DEMO_TEST_ID_LAST)) continue;
      const float battery = static_cast<float>(robot.battery) / 100.0f;
      const bool offline =
          (robot.flags & (LS_ROBOT_FLAG_MANUAL_OFF |
                          LS_ROBOT_FLAG_DEPLETED)) != 0 ||
          (robot.flags & LS_ROBOT_FLAG_CONNECTED) == 0;
      const auto robot_color = offline
          ? color(0.55f, 0.57f, 0.60f)
          : color(1.0f - battery, battery, 0.05f);
      array.markers.push_back(make_marker(
          static_cast<int>(robot.id), "robots",
          visualization_msgs::msg::Marker::SPHERE, robot.x, robot.y, 0.3,
          robot_marker_size, robot_marker_size, robot_marker_size,
          robot_color));
      std::string state;
      if (robot.flags & LS_ROBOT_FLAG_DEPLETED) {
        state = " DEPLETED OFFLINE";
      } else if (robot.flags & LS_ROBOT_FLAG_MANUAL_OFF) {
        state = " POWER OFF";
      } else if (offline) {
        state = " OFFLINE";
      } else if (robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) {
        state = " lease=" + std::to_string(robot.resource_type) + ":" +
                std::to_string(robot.resource_index);
        if (robot.resource_type == 2 && robot.battery <= 40) {
          state += " seek_charger";
        }
      } else if (robot.battery <= 40 &&
                 lease_rviz::is_in_charging_waiting_zone(robot.x, robot.y)) {
        state = " CHARGER QUEUE AREA";
      } else {
        state = robot.battery < 40 ? " seeking_charger" : " online";
      }
      const std::string text = "R" + std::to_string(robot.id) + " " +
          std::to_string(robot.battery) + "%" + state;
      array.markers.push_back(make_marker(
          static_cast<int>(robot.id), "robot_labels",
          visualization_msgs::msg::Marker::TEXT_VIEW_FACING, robot.x, robot.y,
          0.65, 0.0, 0.0, robot_label_size,
          color(1.0f, 1.0f, 1.0f), text));
    }
    publisher_->publish(array);
  }

  std::string host_;
  std::string port_;
  std::string credentials_path_;
  int socket_{-1};
  rclcpp::Publisher<visualization_msgs::msg::MarkerArray>::SharedPtr publisher_;
  rclcpp::TimerBase::SharedPtr timer_;
};

int main(int argc, char **argv) {
  rclcpp::init(argc, argv);
  try {
    rclcpp::spin(std::make_shared<LeaseVisualizer>());
  } catch (const std::exception &error) {
    RCLCPP_FATAL(rclcpp::get_logger("lease_visualizer"), "%s", error.what());
    rclcpp::shutdown();
    return 1;
  }
  rclcpp::shutdown();
  return 0;
}
