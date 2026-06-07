# src CMakeLists.txt

add_executable(btmcu-bridge
    main.c
    transport.c
    pen.c
    keyboard.c
    uinput_sink.c
)
