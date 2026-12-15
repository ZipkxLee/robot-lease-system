import os
import shutil

from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch.actions import (
    DeclareLaunchArgument,
    GroupAction,
    IncludeLaunchDescription,
    OpaqueFunction,
)
from launch.conditions import IfCondition
from launch.launch_description_sources import PythonLaunchDescriptionSource
from launch.substitutions import LaunchConfiguration
from launch_ros.actions import Node, SetRemap
from launch_ros.parameter_descriptions import ParameterValue


def launch_simulation(context):
    robot_count = int(LaunchConfiguration("robot_count").perform(context))
    if robot_count < 1 or robot_count > 4:
        raise RuntimeError("robot_count must be between 1 and 4 for this demo")
    if shutil.which("gz") is None:
        raise RuntimeError(
            "Gazebo CLI 'gz' is not on PATH; source /opt/ros/jazzy/setup.bash "
            "before launching the simulation"
        )

    nav2_share = get_package_share_directory("nav2_bringup")
    sim_share = get_package_share_directory("nav2_minimal_tb3_sim")
    rviz_share = get_package_share_directory("lease_rviz")
    simulation_launch = os.path.join(
        nav2_share, "launch", "tb3_simulation_launch.py"
    )
    map_file = os.path.join(nav2_share, "maps", "tb3_sandbox.yaml")
    params_file = os.path.join(nav2_share, "params", "nav2_params.yaml")
    world_file = os.path.join(sim_share, "worlds", "tb3_sandbox.sdf.xacro")
    robot_sdf = os.path.join(sim_share, "urdf", "gz_waffle.sdf.xacro")
    headless = LaunchConfiguration("headless")

    actions = []
    for index in range(robot_count):
        robot_id = 501 + index
        namespace = f"robot_{robot_id}"
        robot_simulation = IncludeLaunchDescription(
            PythonLaunchDescriptionSource(simulation_launch),
            launch_arguments={
                "namespace": namespace,
                "use_namespace": "True",
                "slam": "False",
                "map": map_file,
                "use_sim_time": "True",
                "params_file": params_file,
                "autostart": "True",
                "use_composition": "False",
                "use_respawn": "False",
                "use_rviz": "False",
                "use_simulator": "True" if index == 0 else "False",
                "use_robot_state_pub": "True",
                "headless": headless,
                "world": world_file,
                "robot_name": f"turtlebot3_waffle_{robot_id}",
                "robot_sdf": robot_sdf,
                "x_pose": "-2.0",
                "y_pose": str(-0.5 + 0.6 * index),
            }.items(),
        )
        if index == 0:
            actions.append(robot_simulation)
        else:
            actions.append(
                GroupAction(
                    scoped=True,
                    actions=[
                        SetRemap(src="/clock", dst=f"/clock_{namespace}"),
                        robot_simulation,
                    ],
                )
            )

    host = LaunchConfiguration("server_host")
    port = LaunchConfiguration("server_port")
    port_parameter = ParameterValue(port, value_type=int)
    launch_rviz = LaunchConfiguration("launch_rviz")
    launch_visualizer = LaunchConfiguration("launch_visualizer")
    credentials_file = os.environ.get("LEASE_CREDENTIALS_FILE", "")
    if not credentials_file:
        raise RuntimeError(
            "LEASE_CREDENTIALS_FILE must point to a protected credential file"
        )
    if not os.environ.get("LEASE_TLS_CA"):
        raise RuntimeError("LEASE_TLS_CA must point to the trusted TLS certificate")
    actions.extend(
        [
            Node(
                condition=IfCondition(launch_visualizer),
                package="lease_rviz",
                executable="lease_visualizer",
                name="lease_visualizer",
                parameters=[
                    {
                        "host": host,
                        "port": port_parameter,
                        "credentials_file": credentials_file,
                    }
                ],
                output="screen",
            ),
            Node(
                package="lease_rviz",
                executable="lease_nav2_coordinator",
                name="lease_nav2_coordinator",
                parameters=[
                    {
                        "use_sim_time": True,
                        "host": host,
                        "port": port_parameter,
                        "credentials_file": credentials_file,
                        "robot_count": robot_count,
                        "first_robot_id": 501,
                    }
                ],
                output="screen",
            ),
            Node(
                condition=IfCondition(launch_rviz),
                package="rviz2",
                executable="rviz2",
                arguments=[
                    "-d",
                    os.path.join(rviz_share, "rviz", "lease.rviz"),
                ],
                output="screen",
            ),
        ]
    )
    return actions


def generate_launch_description():
    return LaunchDescription(
        [
            DeclareLaunchArgument(
                "robot_count",
                default_value="2",
                description="Number of Nav2 robots to simulate (1..4)",
            ),
            DeclareLaunchArgument(
                "server_host",
                default_value="127.0.0.1",
                description="Lease server host",
            ),
            DeclareLaunchArgument(
                "server_port",
                default_value="17077",
                description="Lease server TCP port",
            ),
            DeclareLaunchArgument(
                "headless",
                default_value="False",
                description="Run Gazebo without its GUI",
            ),
            DeclareLaunchArgument(
                "launch_rviz",
                default_value="True",
                description="Start the lease and Nav2 RViz view",
            ),
            DeclareLaunchArgument(
                "launch_visualizer",
                default_value="True",
                description="Start the lease MarkerArray publisher",
            ),
            OpaqueFunction(function=launch_simulation),
        ]
    )
