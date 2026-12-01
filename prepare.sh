#!/usr/bin/env bash
set -euo pipefail
apt=(apt-get)
if (( EUID != 0 )); then
  apt=(sudo apt-get)
fi
"${apt[@]}" update
"${apt[@]}" install -y build-essential gfortran cmake pkg-config libfftw3-dev libboost-dev \
  nlohmann-json3-dev libcurl4-openssl-dev ca-certificates qtbase5-dev qtmultimedia5-dev libqt5multimedia5-plugins libsamplerate0-dev

