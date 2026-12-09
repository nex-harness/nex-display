const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{
        .default_target = .{
            .cpu_arch = .x86_64,
            .os_tag = .linux,
            .abi = .gnu,
            .glibc_version = .{ .major = 2, .minor = 28, .patch = 0 },
        },
    });
    const optimize = b.standardOptimizeOption(.{});

    const version = b.option([]const u8, "version", "Nex Display version string") orelse "0.1.0";

    const arch_dir = switch (target.result.cpu.arch) {
        .x86_64 => "linux-amd64",
        .aarch64 => "linux-arm64",
        else => @panic("Unsupported Linux CPU arch (expected x86_64 or aarch64)"),
    };

    const sysroot_inc = b.fmt("../build/{s}/sysroot/include", .{arch_dir});
    const sysroot_lib = b.fmt("../build/{s}/sysroot/lib", .{arch_dir});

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
    root_mod.addIncludePath(b.path("src/wayland"));
    root_mod.addIncludePath(b.path("src/encode"));
    root_mod.addIncludePath(b.path(sysroot_inc));

    root_mod.addCSourceFiles(.{
        .files = &.{
            "src/main.c",
            "src/wayland/wayland_c.c",
            "src/encode/encoder_c.c",
        },
        .flags = c_flags,
    });

    // Link prebuilt static dependencies in topological order
    const static_libs = &[_][]const u8{
        "libwayland-server.a",
        "libffi.a",
        "libopenh264.a",
        "libkvazaar.a",
        "libSvtAv1Enc.a",
        "libyuv.a",
    };
    for (static_libs) |lib_name| {
        root_mod.addObjectFile(b.path(b.fmt("{s}/{s}", .{ sysroot_lib, lib_name })));
    }

    root_mod.linkSystemLibrary("m", .{});
    root_mod.linkSystemLibrary("pthread", .{});
    root_mod.linkSystemLibrary("dl", .{});

    const exe = b.addExecutable(.{
        .name = "nex-display",
        .root_module = root_mod,
    });

    b.installArtifact(exe);
}
