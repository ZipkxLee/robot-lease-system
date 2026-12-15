import os

from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, OpaqueFunction
from launch.conditions import IfCondition
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node
from launch_ros.parameter_descriptions import ParameterValue


def launch_fleet(context):
    credentials_file = os.environ.get("LEASE_CREDENTIALS_FILE", "")
    if not credentials_file:
        raise RuntimeError(
            "LEASE_CREDENTIALS_FILE must point to a protected credential file"
        )
    if not os.environ.get("LEASE_TLS_CA"):
        raise RuntimeError("LEASE_TLS_CA must point to the trusted TLS certificate")

    host = LaunchConfiguration("server_host")
    port = ParameterValue(LaunchConfiguration("server_port"), value_type=int)
    robot_count = ParameterValue(
        LaunchConfiguration("robot_count"), value_type=int
    )
    first_robot_id = ParameterValue(
        LaunchConfiguration("first_robot_id"), value_type=int
    )
    rviz_share = get_package_share_directory("lease_rviz")

    return [
        Node(
            condition=IfCondition(LaunchConfiguration("launch_visualizer")),
            package="lease_rviz",
            executable="lease_visualizer",
            name="lease_visualizer",
            parameters=[
                {
                    "host": host,
                    "port": port,
                    "credentials_file": credentials_file,
                }
            ],
            output="screen",
        ),
        Node(
            package="lease_rviz",
            executable="lease_rviz_fleet_simulator",
            name="lease_rviz_fleet_simulator",
            parameters=[
                {
                    "host": host,
                    "port": port,
                    "credentials_file": credentials_file,
                    "robot_count": robot_count,
                    "first_robot_id": first_robot_id,
                }
            ],
            output="screen",
        ),
        Node(
            condition=IfCondition(LaunchConfiguration("launch_rviz")),
            package="rviz2",
            executable="rviz2",
            arguments=["-d", os.path.join(rviz_share, "rviz", "lease.rviz")],
            output="screen",
        ),
    ]


def generate_launch_description():
    return LaunchDescription(
        [
            DeclareLaunchArgument(
                "server_host",
                default_value="127.0.0.1",
                description="Lease server host",
            ),
            DeclareLaunchArgument(
                "server_port",
                default_value="17077",
                description="Lease server port",
            ),
            DeclareLaunchArgument(
                "robot_count",
                default_value="100",
                description="Number of virtual robots to simulate (1..400)",
            ),
            DeclareLaunchArgument(
                "first_robot_id",
                default_value="101",
                description="First virtual robot ID",
            ),
            DeclareLaunchArgument(
                "launch_visualizer",
                default_value="True",
                description="Start the lease snapshot publisher",
            ),
            DeclareLaunchArgument(
                "launch_rviz",
                default_value="True",
                description="Start RViz2 with the lease configuration",
            ),
            OpaqueFunction(function=launch_fleet),
        ]
    )
