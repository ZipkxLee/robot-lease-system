.PHONY: all clean ros

BUILD_DIR ?= build

all:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=RelWithDebInfo
	cmake --build $(BUILD_DIR) --parallel

ros: all
	colcon build --base-paths part3_ros2_visualization --build-base ros2_ws/build --install-base ros2_ws/install --cmake-clean-cache --cmake-force-configure

clean:
	rm -rf $(BUILD_DIR) ros2_ws/build ros2_ws/install ros2_ws/log
