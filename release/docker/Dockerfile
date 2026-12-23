FROM ubuntu:24.04

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates git g++ cmake ninja-build python3-venv \
      libgl1-mesa-dev libegl1-mesa-dev libxkbcommon-x11-0 libxcb-cursor0 \
    && rm -rf /var/lib/apt/lists/*

RUN python3 -m venv /opt/aqt \
    && /opt/aqt/bin/pip install --no-cache-dir aqtinstall==3.3.0 \
    && /opt/aqt/bin/aqt install-qt linux desktop 6.8.3 linux_gcc_64 \
         --outputdir /opt/qt --archives qtbase icu --modules qtserialport

ENV CMAKE_PREFIX_PATH=/opt/qt/6.8.3/gcc_64 \
    QT_QPA_PLATFORM=offscreen
WORKDIR /src
