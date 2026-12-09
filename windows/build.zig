const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{
        .default_target = .{
            .cpu_arch = .x86_64,
            .os_tag = .windows,
            .abi = .gnu,
        },
    });
    const optimize = b.standardOptimizeOption(.{});
    const version = b.option([]const u8, "version", "Nex Display version string") orelse "0.1.0";

    const root_mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = true,
        .link_libcpp = true,
    });

    const ver_define = b.fmt("-DNEX_DISPLAY_VERSION=\"{s}\"", .{version});

    const c_flags = &[_][]const u8{
        "-std=c11",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        ver_define,
    };

    root_mod.addIncludePath(b.path("../protocol"));
    root_mod.addIncludePath(b.path("src"));
    root_mod.addIncludePath(b.path("../build/windows-amd64/sysroot/include"));

    root_mod.addCSourceFiles(.{
        .files = &.{
            "src/main.c",
            "src/encoder_win.c",
        },
        .flags = c_flags,
    });

    root_mod.addObjectFile(b.path("../build/windows-amd64/sysroot/lib/libopenh264.a"));
    root_mod.addObjectFile(b.path("../build/windows-amd64/sysroot/lib/libyuv.a"));

    root_mod.linkSystemLibrary("ws2_32", .{});
    root_mod.linkSystemLibrary("gdi32", .{});
    root_mod.linkSystemLibrary("user32", .{});

    const exe = b.addExecutable(.{
        .name = "nex-display",
        .root_module = root_mod,
    });

    b.installArtifact(exe);
}
