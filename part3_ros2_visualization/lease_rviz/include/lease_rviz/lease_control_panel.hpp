#ifndef LEASE_RVIZ_LEASE_CONTROL_PANEL_HPP
#define LEASE_RVIZ_LEASE_CONTROL_PANEL_HPP

// RViz 租約控制面板的介面：宣告 UI 控制項、狀態刷新與伺服器操作入口。
#include <cstdint>
#include <memory>

#include <rviz_common/panel.hpp>
#include <rclcpp/rclcpp.hpp>
#include <std_msgs/msg/u_int32_multi_array.hpp>

class QComboBox;
class QDoubleSpinBox;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTimer;
class QLabel;

namespace lease_rviz {

class LeaseControlPanel final : public rviz_common::Panel {
  Q_OBJECT

 public:
  explicit LeaseControlPanel(QWidget *parent = nullptr);
  ~LeaseControlPanel() override = default;

 private:
  // 將網路請求與 Qt UI 更新分離，並在背景工作完成後刷新顯示。
  void refresh();
  void start_task(int opcode);
  void set_busy(bool busy);
  void publish_power_command(uint32_t command, const char *description);

  std::shared_ptr<rclcpp::Node> control_node_;
  rclcpp::Publisher<std_msgs::msg::UInt32MultiArray>::SharedPtr
      power_command_publisher_;
  QLineEdit *host_;
  QLineEdit *port_;
  QLineEdit *credentials_file_;
  QSpinBox *robot_id_;
  QComboBox *resource_type_;
  QSpinBox *resource_index_;
  QSpinBox *ttl_;
  QSpinBox *battery_;
  QDoubleSpinBox *x_;
  QDoubleSpinBox *y_;
  QPushButton *refresh_button_;
  QPushButton *acquire_button_;
  QPushButton *renew_button_;
  QPushButton *release_button_;
  QPushButton *status_button_;
  QPushButton *power_off_button_;
  QPushButton *reboot_button_;
  QPushButton *rescue_reset_button_;
  QTableWidget *resources_table_;
  QTableWidget *robots_table_;
  QLabel *status_label_;
  QTimer *refresh_timer_;
  bool busy_{false};

  Q_SLOT void on_refresh_clicked();
  Q_SLOT void on_acquire_clicked();
  Q_SLOT void on_renew_clicked();
  Q_SLOT void on_release_clicked();
  Q_SLOT void on_status_clicked();
  Q_SLOT void on_power_off_clicked();
  Q_SLOT void on_reboot_clicked();
  Q_SLOT void on_rescue_reset_clicked();
};

}  // namespace lease_rviz

#endif
