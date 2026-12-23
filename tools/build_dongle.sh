#!/usr/bin/env bash
# Build firmware/dongle:  tools/build_dongle.sh [upload|release]   (PORT=/dev/ttyACM0 by default)
exec "$(dirname "${BASH_SOURCE[0]}")/fw_build.sh" dongle "$@"
