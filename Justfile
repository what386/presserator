default:
    just --list

build:
    idf.py build

host:
    cmake -S src/host -B build/host
    cmake --build build/host

run *args: host
    just host
    build/host/presserator-host {{args}}

target:
    idf.py set-target "$IDF_TARGET"

menuconfig:
    idf.py menuconfig

flash: build
    idf.py flash

# Flash firmware and set a new Bluetooth pairing code.
provision port="/dev/ttyACM0": build
    python scripts/flash.py --firmware-dir build --port {{quote(port)}}

monitor:
    idf.py monitor

flash-monitor:
    idf.py flash monitor

clean:
    idf.py fullclean

verify: build

verify-release: verify

prepare version:
    scripts/release/prepare.sh {{version}}

promote:
    scripts/release/promote.sh

publish version:
    scripts/release/publish.sh {{version}}
    git switch dev
    printf "ready" > .release-state

resync:
    scripts/release/resync.sh
