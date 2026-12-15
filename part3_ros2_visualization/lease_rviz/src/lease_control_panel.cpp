#include "lease_rviz/lease_control_panel.hpp"

#include "lease/auth.h"
#include "lease/protocol.h"
#include "lease/socket.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <QAbstractItemView>
#include <QComboBox>
#include <QColor>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMetaType>
#include <QPushButton>
#include <QSpinBox>
#include <QStringList>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <pluginlib/class_list_macros.hpp>
#include <unistd.h>

namespace {
constexpr uint32_t kObserverId = 0xfffffffdu;
constexpr uint16_t kResponseFlag = 1u;
constexpr int kTimeoutMs = LS_DEFAULT_TIMEOUT_MS;

struct RobotRow {
  uint32_t id;
  uint8_t battery;
  uint8_t flags;
  uint8_t resource_type;
  uint8_t resource_index;
  float x;
  float y;
  uint64_t lease_id;
  uint64_t expiry_ms;
  uint64_t remaining_ms;
};

struct ResourceRow {
  uint8_t type;
  uint8_t index;
  bool occupied;
  uint32_t owner;
  uint64_t remaining_ms;
};

struct PanelResult {
  bool success{false};
  QString message;
  uint64_t total_requests{0};
  std::vector<RobotRow> robots;
  std::vector<ResourceRow> resources;
};

bool transact(int socket, uint8_t opcode, uint32_t request_id,
              const uint8_t *body, uint32_t body_len, ls_packet &reply) {
  return ls_send_packet(socket, opcode, 0, request_id, body, body_len,
                        kTimeoutMs) == 0 &&
         ls_recv_packet(socket, &reply, kTimeoutMs) == 0 &&
         reply.opcode == opcode && (reply.flags & kResponseFlag) != 0 &&
         reply.request_id == request_id && reply.payload_len >= 4;
}

bool authenticate(int socket, uint32_t robot_id,
                  const std::string &credentials_path,
                  uint32_t permissions) {
  ls_credential credential{};
  const bool loaded =
      ls_load_credential_for_id(credentials_path.c_str(), robot_id,
                                permissions, &credential) == 0;
  const bool authenticated =
      loaded && ls_client_authenticate(socket, &credential, kTimeoutMs) == 0;
  ls_clear_credential(&credential);
  return authenticated;
}

bool read_snapshot(int socket, uint32_t request_id, PanelResult &result) {
  ls_packet reply{};
  if (!transact(socket, LS_OP_GET_SYSINFO, request_id, nullptr, 0, reply) ||
      ls_get_u32(reply.payload) != LS_STATUS_OK || reply.payload_len < 20) {
    result.message = "讀取伺服器狀態失敗，或回應格式錯誤";
    return false;
  }
  const uint32_t robot_count = ls_get_u32(reply.payload + 4);
  const uint32_t resource_count = ls_get_u32(reply.payload + 8);
  const uint64_t expected = 20ull + static_cast<uint64_t>(robot_count) * 32ull +
                            static_cast<uint64_t>(resource_count) * 16ull;
  if (robot_count > 512 || resource_count != LS_RESOURCE_COUNT ||
      expected != reply.payload_len) {
    result.message = "伺服器狀態格式版本不相容";
    return false;
  }
  result.total_requests = ls_get_u64(reply.payload + 12);
  size_t cursor = 20;
  result.robots.reserve(robot_count);
  for (uint32_t i = 0; i < robot_count; ++i, cursor += 32) {
    result.robots.push_back(RobotRow{
        ls_get_u32(reply.payload + cursor),
        reply.payload[cursor + 4],
        reply.payload[cursor + 5],
        reply.payload[cursor + 6],
        reply.payload[cursor + 7],
        ls_get_f32(reply.payload + cursor + 8),
        ls_get_f32(reply.payload + cursor + 12),
        ls_get_u64(reply.payload + cursor + 16),
        ls_get_u64(reply.payload + cursor + 24),
        0});
  }
  result.resources.reserve(resource_count);
  for (uint32_t i = 0; i < resource_count; ++i, cursor += 16) {
    result.resources.push_back(ResourceRow{
        reply.payload[cursor],
        reply.payload[cursor + 1],
        reply.payload[cursor + 2] != 0,
        ls_get_u32(reply.payload + cursor + 4),
        ls_get_u64(reply.payload + cursor + 8)});
  }
  uint64_t snapshot_ms = 0;
  bool have_snapshot_time = false;
  for (const ResourceRow &resource : result.resources) {
    if (!resource.occupied) continue;
    for (const RobotRow &robot : result.robots) {
      if ((robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) != 0 &&
          resource.owner == robot.id &&
          resource.type == robot.resource_type &&
          resource.index == robot.resource_index) {
        if (robot.expiry_ms < resource.remaining_ms) {
          result.message = "伺服器租約時間格式錯誤";
          return false;
        }
        snapshot_ms = robot.expiry_ms - resource.remaining_ms;
        have_snapshot_time = true;
        break;
      }
    }
    if (have_snapshot_time) break;
  }
  for (RobotRow &robot : result.robots) {
    if ((robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) == 0) continue;
    if (!have_snapshot_time || robot.expiry_ms < snapshot_ms) {
      result.message = "伺服器租約狀態不一致";
      return false;
    }
    robot.remaining_ms = robot.expiry_ms - snapshot_ms;
  }
  return true;
}

QString status_text(uint32_t status) {
  switch (status) {
    case LS_STATUS_OK: return "成功";
    case LS_STATUS_BUSY: return "資源目前忙碌";
    case LS_STATUS_INVALID: return "請求參數無效";
    case LS_STATUS_UNAUTHENTICATED: return "需要先登入";
    case LS_STATUS_NOT_OWNER: return "所選機器人不持有此租約";
    case LS_STATUS_NOT_FOUND: return "找不到租約";
    case LS_STATUS_FORBIDDEN: return "此憑證沒有執行此操作的權限";
    default: return "伺服器錯誤";
  }
}

PanelResult execute_task(const std::string &host, const std::string &port,
                         const std::string &credentials_path,
                         uint32_t robot_id,
                         uint8_t resource_type, uint8_t resource_index,
                         uint16_t ttl, uint8_t battery, float x, float y,
                         int opcode) {
  PanelResult result;
  const char *tls_ca_path = std::getenv("LEASE_TLS_CA");
  if (!tls_ca_path || !*tls_ca_path) {
    result.message = "缺少 LEASE_TLS_CA，無法建立 TLS 1.3 連線";
    return result;
  }
  if (opcode == 0) {
    const int observer_socket =
        ls_connect_tcp(host.c_str(), port.c_str(), kTimeoutMs);
    if (observer_socket < 0) {
      result.message = "無法連線伺服器，請檢查 IP、埠號與網路";
      return result;
    }
    if (!authenticate(observer_socket, kObserverId, credentials_path,
                      LS_PERMISSION_SYSINFO)) {
      ls_close_tcp(observer_socket);
      result.message = "登入失敗；請確認觀察者憑證與讀取權限";
      return result;
    }
    result.success = read_snapshot(observer_socket, 3, result);
    if (result.success) {
      result.message = QString("已連線；伺服器累計處理 %1 個請求")
                           .arg(static_cast<qulonglong>(result.total_requests));
    }
    ls_close_tcp(observer_socket);
    return result;
  }

  uint64_t lease_id = 0;
  if (opcode == LS_OP_RENEW_LEASE || opcode == LS_OP_RELEASE_LEASE) {
    int observer_socket =
        ls_connect_tcp(host.c_str(), port.c_str(), kTimeoutMs);
    if (observer_socket < 0) {
      result.message = "無法連線伺服器以查詢租約";
      return result;
    }
    if (!authenticate(observer_socket, kObserverId, credentials_path,
                      LS_PERMISSION_SYSINFO)) {
      ls_close_tcp(observer_socket);
      result.message = "觀察者登入失敗；請確認唯讀憑證";
      return result;
    }
    if (!read_snapshot(observer_socket, 3, result)) {
      ls_close_tcp(observer_socket);
      return result;
    }
    ls_close_tcp(observer_socket);
    for (const RobotRow &robot : result.robots) {
      if (robot.id == robot_id &&
          (robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) != 0 &&
          robot.resource_type == resource_type &&
          robot.resource_index == resource_index) {
        lease_id = robot.lease_id;
        break;
      }
    }
    if (!lease_id) {
      result.success = false;
      result.message = "所選機器人目前沒有持有此資源租約";
      return result;
    }
  }

  int socket = ls_connect_tcp(host.c_str(), port.c_str(), kTimeoutMs);
  if (socket < 0) {
    result.message = "無法連線伺服器，請檢查 IP、埠號與網路";
    return result;
  }
  auto close_socket = [&socket]() {
    if (socket >= 0) {
      ls_close_tcp(socket);
      socket = -1;
    }
  };
  if (!authenticate(socket, robot_id, credentials_path,
                    LS_PERMISSION_ROBOT_OPS)) {
    close_socket();
    result.message = "登入失敗；請確認此機器人的憑證與權限";
    return result;
  }
  const uint32_t request_id = 3;
  uint8_t body[16]{};
  uint32_t body_len = 0;
  if (opcode == LS_OP_REQUEST_LEASE) {
    body[0] = resource_type;
    body[1] = resource_index;
    ls_put_u16(body + 2, ttl);
    body_len = 4;
  } else if (opcode == LS_OP_RENEW_LEASE) {
    ls_put_u64(body, lease_id);
    ls_put_u16(body + 8, ttl);
    body_len = 10;
  } else if (opcode == LS_OP_RELEASE_LEASE) {
    ls_put_u64(body, lease_id);
    body_len = 8;
  } else if (opcode == LS_OP_STATUS) {
    ls_put_u32(body, robot_id);
    body[4] = battery;
    ls_put_f32(body + 8, x);
    ls_put_f32(body + 12, y);
    body_len = 16;
  }

  ls_packet reply{};
  if (!transact(socket, static_cast<uint8_t>(opcode), request_id,
                body, body_len, reply)) {
    close_socket();
    result.message = "請求逾時，或回應未通過協定驗證";
    return result;
  }
  const uint32_t status = ls_get_u32(reply.payload);
  result.success = status == LS_STATUS_OK;
  result.message = status_text(status);
  if (opcode == LS_OP_REQUEST_LEASE && result.success && reply.payload_len >= 20) {
    result.message = QString("租約申請成功，ID：%1")
                         .arg(static_cast<qulonglong>(ls_get_u64(reply.payload + 4)));
  } else if (opcode == LS_OP_RENEW_LEASE && result.success &&
             reply.payload_len >= 12) {
    result.message = "租約已續約";
  } else if (opcode == LS_OP_RELEASE_LEASE && result.success) {
    result.message = "租約已釋放";
  } else if (opcode == LS_OP_STATUS && result.success) {
    result.message = "機器人電量與座標已更新";
  }
  if ((opcode == LS_OP_REQUEST_LEASE && reply.payload_len != 20) ||
      (opcode == LS_OP_RENEW_LEASE && reply.payload_len != 12) ||
      ((opcode == LS_OP_RELEASE_LEASE || opcode == LS_OP_STATUS) &&
       reply.payload_len != 4)) {
    result.success = false;
    result.message = "伺服器回應欄位不符合協定";
  }
  const QString action_message = result.message;
  PanelResult updated_snapshot;
  close_socket();
  int observer_socket = ls_connect_tcp(host.c_str(), port.c_str(), kTimeoutMs);
  if (observer_socket >= 0 &&
      authenticate(observer_socket, kObserverId, credentials_path,
                    LS_PERMISSION_SYSINFO) &&
      read_snapshot(observer_socket, 3, updated_snapshot)) {
    result.total_requests = updated_snapshot.total_requests;
    result.robots = std::move(updated_snapshot.robots);
    result.resources = std::move(updated_snapshot.resources);
  }
  if (observer_socket >= 0) ls_close_tcp(observer_socket);
  result.message = action_message;
  return result;
}
}  // namespace

namespace lease_rviz {

template <typename Result>
void populate_tables(const Result &result, QTableWidget *resources_table,
                     QTableWidget *robots_table) {
  if (!result.success && result.robots.empty() && result.resources.empty()) {
    resources_table->setRowCount(0);
    robots_table->setRowCount(0);
    return;
  }

  resources_table->setRowCount(static_cast<int>(result.resources.size()));
  for (size_t i = 0; i < result.resources.size(); ++i) {
    const ResourceRow &resource = result.resources[i];
    const bool charger = resource.type == 1;
    const bool demo = charger ? resource.index == LS_DEMO_CHARGER_INDEX
                              : resource.index == LS_DEMO_CORRIDOR_INDEX;
    const QString name = QString("%1%2-%3")
        .arg(demo ? "展示" : "")
        .arg(charger ? "充電樁" : "關鍵通道")
        .arg(resource.index);
    QStringList owners;
    QStringList lease_ids;
    QStringList remaining;
    for (const RobotRow &robot : result.robots) {
      if ((robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) != 0 &&
          robot.resource_type == resource.type &&
          robot.resource_index == resource.index) {
        owners.append(QString::number(robot.id));
        lease_ids.append(QString::number(robot.lease_id));
        remaining.append(QString("%1 s").arg(robot.remaining_ms / 1000.0, 0, 'f', 1));
      }
    }
    const int capacity = charger || demo ? 1 : LS_CORRIDOR_CAPACITY;
    const int count = owners.size();
    resources_table->setItem(static_cast<int>(i), 0, new QTableWidgetItem(name));
    resources_table->setItem(static_cast<int>(i), 1,
        new QTableWidgetItem(QString("%1/%2").arg(count).arg(capacity)));
    resources_table->setItem(static_cast<int>(i), 2,
        new QTableWidgetItem(owners.isEmpty() ? "-" : owners.join(", ")));
    resources_table->setItem(static_cast<int>(i), 3,
        new QTableWidgetItem(remaining.isEmpty() ? "-" : remaining.join(", ")));
    resources_table->setItem(static_cast<int>(i), 4,
        new QTableWidgetItem(lease_ids.isEmpty() ? "-" : lease_ids.join(", ")));
    resources_table->item(static_cast<int>(i), 1)->setForeground(
        count >= capacity ? QColor("#c62828")
                          : count > 0 ? QColor("#ef6c00") : QColor("#2e7d32"));
  }

  robots_table->setRowCount(static_cast<int>(result.robots.size()));
  for (size_t i = 0; i < result.robots.size(); ++i) {
    const RobotRow &robot = result.robots[i];
    robots_table->setItem(static_cast<int>(i), 0,
        new QTableWidgetItem(QString::number(robot.id)));
    QString state;
    QColor state_color("#2e7d32");
    if (robot.flags & LS_ROBOT_FLAG_DEPLETED) {
      state = "電量耗盡 / 離線";
      state_color = QColor("#757575");
    } else if (robot.flags & LS_ROBOT_FLAG_MANUAL_OFF) {
      state = "手動關機";
      state_color = QColor("#757575");
    } else if ((robot.flags & LS_ROBOT_FLAG_CONNECTED) == 0) {
      state = "離線";
      state_color = QColor("#757575");
    } else {
      state = "線上";
    }
    auto *state_item = new QTableWidgetItem(state);
    state_item->setForeground(state_color);
    robots_table->setItem(static_cast<int>(i), 1, state_item);
    auto *battery_item = new QTableWidgetItem(QString("%1%").arg(robot.battery));
    battery_item->setForeground(robot.battery < 25
        ? QColor("#c62828") : robot.battery < 60 ? QColor("#ef6c00") : QColor("#2e7d32"));
    robots_table->setItem(static_cast<int>(i), 2, battery_item);
    robots_table->setItem(static_cast<int>(i), 3,
        new QTableWidgetItem(QString("%1, %2")
            .arg(robot.x, 0, 'f', 1).arg(robot.y, 0, 'f', 1)));
    const bool lease_active =
        (robot.flags & LS_ROBOT_FLAG_LEASE_ACTIVE) != 0;
    robots_table->setItem(static_cast<int>(i), 4,
        new QTableWidgetItem(lease_active ? QString::number(robot.lease_id) : "-"));
    robots_table->setItem(static_cast<int>(i), 5,
        new QTableWidgetItem(lease_active
            ? QString("%1-%2").arg(robot.resource_type == 1 ? "充電樁" : "通道")
                  .arg(robot.resource_index) : "-"));
    robots_table->setItem(static_cast<int>(i), 6,
        new QTableWidgetItem(lease_active
            ? QString("%1 s").arg(robot.remaining_ms / 1000.0, 0, 'f', 1) : "-"));
  }
}

LeaseControlPanel::LeaseControlPanel(QWidget *parent) : rviz_common::Panel(parent) {
  control_node_ = std::make_shared<rclcpp::Node>("lease_control_panel");
  power_command_publisher_ =
      control_node_->create_publisher<std_msgs::msg::UInt32MultiArray>(
          "lease_robot_power_control", rclcpp::QoS(10));

  auto *root = new QVBoxLayout;
  auto *connection_form = new QFormLayout;
  host_ = new QLineEdit("127.0.0.1");
  port_ = new QLineEdit("17077");
  credentials_file_ =
      new QLineEdit(QString::fromUtf8(qgetenv("LEASE_CREDENTIALS_FILE")));
  credentials_file_->setPlaceholderText(
      "Set LEASE_CREDENTIALS_FILE or enter a protected file path");
  connection_form->addRow("伺服器 IP/主機", host_);
  connection_form->addRow("TCP 埠號", port_);
  connection_form->addRow("機器人憑證檔", credentials_file_);
  root->addLayout(connection_form);

  auto *robot_form = new QFormLayout;
  robot_id_ = new QSpinBox;
  robot_id_->setRange(1, 512);
  robot_id_->setValue(1);
  resource_type_ = new QComboBox;
  resource_type_->addItem("充電樁", 1);
  resource_type_->addItem("關鍵通道", 2);
  resource_index_ = new QSpinBox;
  resource_index_->setRange(0, LS_CHARGER_COUNT - 1);
  connect(resource_type_, QOverload<int>::of(&QComboBox::currentIndexChanged),
          this, [this](int) {
            resource_index_->setMaximum(
                resource_type_->currentData().toInt() == 1
                    ? LS_CHARGER_COUNT - 1
                    : LS_CORRIDOR_COUNT - 1);
          });
  ttl_ = new QSpinBox;
  ttl_->setRange(2, 30);
  ttl_->setValue(10);
  battery_ = new QSpinBox;
  battery_->setRange(0, 100);
  battery_->setValue(75);
  x_ = new QDoubleSpinBox;
  x_->setRange(-1000.0, 1000.0);
  x_->setDecimals(1);
  x_->setSingleStep(0.1);
  x_->setSuffix(" m");
  y_ = new QDoubleSpinBox;
  y_->setRange(-1000.0, 1000.0);
  y_->setDecimals(1);
  y_->setSingleStep(0.1);
  y_->setSuffix(" m");
  robot_form->addRow("機器人 ID", robot_id_);
  robot_form->addRow("資源類型", resource_type_);
  robot_form->addRow("資源編號", resource_index_);
  robot_form->addRow("租約 TTL（秒）", ttl_);
  robot_form->addRow("電量（%）", battery_);
  robot_form->addRow("X 座標", x_);
  robot_form->addRow("Y 座標", y_);
  root->addLayout(robot_form);

  auto *actions = new QHBoxLayout;
  refresh_button_ = new QPushButton("連線 / 更新");
  acquire_button_ = new QPushButton("申請租約");
  renew_button_ = new QPushButton("續約");
  release_button_ = new QPushButton("釋放");
  status_button_ = new QPushButton("回報機器人狀態");
  actions->addWidget(refresh_button_);
  actions->addWidget(acquire_button_);
  actions->addWidget(renew_button_);
  actions->addWidget(release_button_);
  actions->addWidget(status_button_);
  root->addLayout(actions);

  auto *power_actions = new QHBoxLayout;
  power_off_button_ = new QPushButton("手動關機");
  reboot_button_ = new QPushButton("重新啟動");
  rescue_reset_button_ = new QPushButton("救援重置（電量 100%）");
  power_actions->addWidget(power_off_button_);
  power_actions->addWidget(reboot_button_);
  power_actions->addWidget(rescue_reset_button_);
  root->addLayout(power_actions);

  status_label_ = new QLabel("尚未連線");
  status_label_->setWordWrap(true);
  root->addWidget(status_label_);

  root->addWidget(new QLabel("資源租約帳本"));
  resources_table_ = new QTableWidget(0, 5);
  resources_table_->setHorizontalHeaderLabels(
      {"資源", "狀態", "持有者", "剩餘 TTL", "租約 ID"});
  resources_table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  resources_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  resources_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  root->addWidget(resources_table_);

  root->addWidget(new QLabel("機器人狀態"));
  robots_table_ = new QTableWidget(0, 7);
  robots_table_->setHorizontalHeaderLabels(
      {"機器人", "狀態", "電量", "座標", "租約 ID", "資源", "剩餘 TTL"});
  robots_table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  robots_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  robots_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  root->addWidget(robots_table_);

  setLayout(root);
  connect(refresh_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_refresh_clicked);
  connect(acquire_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_acquire_clicked);
  connect(renew_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_renew_clicked);
  connect(release_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_release_clicked);
  connect(status_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_status_clicked);
  connect(power_off_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_power_off_clicked);
  connect(reboot_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_reboot_clicked);
  connect(rescue_reset_button_, &QPushButton::clicked,
          this, &LeaseControlPanel::on_rescue_reset_clicked);

  refresh_timer_ = new QTimer(this);
  refresh_timer_->setInterval(2000);
  connect(refresh_timer_, &QTimer::timeout, this, &LeaseControlPanel::refresh);
  refresh_timer_->start();
  refresh();
}

void LeaseControlPanel::on_refresh_clicked() {
  refresh();
}

void LeaseControlPanel::on_acquire_clicked() {
  start_task(LS_OP_REQUEST_LEASE);
}

void LeaseControlPanel::on_renew_clicked() {
  start_task(LS_OP_RENEW_LEASE);
}

void LeaseControlPanel::on_release_clicked() {
  start_task(LS_OP_RELEASE_LEASE);
}

void LeaseControlPanel::on_status_clicked() {
  start_task(LS_OP_STATUS);
}

void LeaseControlPanel::on_power_off_clicked() {
  publish_power_command(LS_ROBOT_COMMAND_POWER_OFF, "手動關機");
}

void LeaseControlPanel::on_reboot_clicked() {
  publish_power_command(LS_ROBOT_COMMAND_REBOOT, "重新啟動");
}

void LeaseControlPanel::on_rescue_reset_clicked() {
  publish_power_command(LS_ROBOT_COMMAND_RESCUE_RESET, "救援重置");
}

void LeaseControlPanel::publish_power_command(uint32_t command,
                                              const char *description) {
  if (!power_command_publisher_) {
    status_label_->setText("機器人控制通道尚未初始化");
    status_label_->setStyleSheet("color: #c62828");
    return;
  }
  std_msgs::msg::UInt32MultiArray message;
  message.data = {static_cast<uint32_t>(robot_id_->value()), command};
  power_command_publisher_->publish(message);
  status_label_->setText(
      QString("%1 命令已送出；請稍候查看機器人狀態")
          .arg(QString::fromUtf8(description)));
  status_label_->setStyleSheet("color: #1565c0");
}

void LeaseControlPanel::refresh() {
  if (!busy_) start_task(0);
}

void LeaseControlPanel::start_task(int opcode) {
  if (busy_) return;
  const std::string host = host_->text().trimmed().toStdString();
  const std::string port = port_->text().trimmed().toStdString();
  const std::string credentials_file =
      credentials_file_->text().trimmed().toStdString();
  const uint32_t robot_id = static_cast<uint32_t>(robot_id_->value());
  const uint8_t type = static_cast<uint8_t>(resource_type_->currentData().toInt());
  const uint8_t index = static_cast<uint8_t>(resource_index_->value());
  const uint16_t ttl = static_cast<uint16_t>(ttl_->value());
  const uint8_t battery = static_cast<uint8_t>(battery_->value());
  const float x = static_cast<float>(x_->value());
  const float y = static_cast<float>(y_->value());

  set_busy(true);
  status_label_->setText(opcode == 0 ? "連線並讀取狀態中..." : "正在處理請求...");
  auto *watcher = new QFutureWatcher<PanelResult>(this);
  connect(watcher, &QFutureWatcher<PanelResult>::finished,
          this, [this, watcher]() {
            const PanelResult result = watcher->result();
            populate_tables(result, resources_table_, robots_table_);
            status_label_->setText(result.message);
            if (!result.success) status_label_->setStyleSheet("color: #c62828");
            else status_label_->setStyleSheet("color: #2e7d32");
            set_busy(false);
            watcher->deleteLater();
          });
  watcher->setFuture(QtConcurrent::run(
      [host, port, credentials_file, robot_id, type, index, ttl, battery, x, y, opcode]() {
        return execute_task(host, port, credentials_file, robot_id, type, index,
                            ttl, battery, x, y, opcode);
      }));
}

void LeaseControlPanel::set_busy(bool busy) {
  busy_ = busy;
  refresh_button_->setEnabled(!busy);
  acquire_button_->setEnabled(!busy);
  renew_button_->setEnabled(!busy);
  release_button_->setEnabled(!busy);
  status_button_->setEnabled(!busy);
  power_off_button_->setEnabled(!busy);
  reboot_button_->setEnabled(!busy);
  rescue_reset_button_->setEnabled(!busy);
}

}  // namespace lease_rviz

PLUGINLIB_EXPORT_CLASS(lease_rviz::LeaseControlPanel, rviz_common::Panel)
