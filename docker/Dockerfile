FROM ros:jazzy-ros-base

ENV DEBIAN_FRONTEND=noninteractive
SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    fontconfig \
    fonts-noto-cjk \
    libssl-dev \
    openssl \
    python3-colcon-common-extensions \
    qtbase5-dev \
    ros-jazzy-rviz2 \
    ros-jazzy-rviz-common \
    tcpdump \
    tshark \
    && fc-cache -f \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace

COPY CMakeLists.txt Makefile ./
COPY part1_server_common/ part1_server_common/
COPY part2_stress_client/ part2_stress_client/
COPY part3_ros2_visualization/ part3_ros2_visualization/
COPY demo/capture-fleet.sh /usr/local/libexec/robot-lease-capture
COPY demo/decrypt_capture.py /usr/local/libexec/robot-lease-decrypt

RUN chmod 755 /usr/local/libexec/robot-lease-capture /usr/local/libexec/robot-lease-decrypt

RUN source /opt/ros/jazzy/setup.bash && make ros

RUN echo "source /opt/ros/jazzy/setup.bash" >> /root/.bashrc \
    && echo "source /workspace/ros2_ws/install/setup.bash" >> /root/.bashrc
