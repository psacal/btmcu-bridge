# Top-level CMakeLists.txt for btmcu-bridge

cmake_minimum_required(VERSION 3.12)
project(btmcu-bridge C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wpedantic")

# No external library dependencies — only libc + Linux kernel ABIs
# (hidraw, uinput, epoll, timerfd, signalfd are all syscall interfaces).

add_subdirectory(src)

# Install rules
include(GNUInstallDirs)

install(TARGETS btmcu-bridge
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES config/btmcu-bridge.default
    DESTINATION /etc/default
    RENAME btmcu-bridge
)

install(FILES config/btmcu-bridge.service
    DESTINATION /usr/lib/systemd/system
)

install(PROGRAMS scripts/find-btmcu-devices.sh
    DESTINATION ${CMAKE_INSTALL_BINDIR}
)

# Install tuner
install(DIRECTORY tuner/
    DESTINATION /usr/local/lib/gaokun-btmcu-bridge-tuner
    FILES_MATCHING
    PATTERN "*.py"
    PATTERN "*.desktop"
    PATTERN "btmcu-bridge-tune"
    PATTERN "__pycache__" EXCLUDE
)

install(FILES tuner/btmcu-bridge-tuner.desktop
    DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/applications
)
