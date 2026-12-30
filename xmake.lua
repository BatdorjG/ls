add_rules("mode.debug", "mode.release")

target("ls")
    set_kind("binary")
    add_files("src/*.c")
    add_cflags("-fopenmp")
    add_ldflags("-fopenmp")
    if is_plat("linux") then
        -- The default C++ linker can pull unused runtimes into this C binary.
        add_ldflags("-Wl,--as-needed")
    end
