"""System libmbim, discovered only when the standalone backend is built."""

def _mbim_repository_impl(ctx):
    pkg_config = ctx.which("pkg-config")
    if not pkg_config:
        fail("The MBIM backend requires pkg-config and libmbim-glib-dev")
    cflags = ctx.execute([pkg_config, "--cflags-only-I", "mbim-glib"])
    libs = ctx.execute([pkg_config, "--libs", "mbim-glib"])
    if cflags.return_code or libs.return_code:
        fail("The MBIM backend requires libmbim-glib-dev: " + cflags.stderr + libs.stderr)
    includes = []
    for flag in cflags.stdout.strip().split(" "):
        if not flag:
            continue
        if not flag.startswith("-I"):
            fail("Unexpected pkg-config include flag: " + flag)
        name = "include" + str(len(includes))
        ctx.symlink(flag[2:], name)
        includes.append(name)
    ctx.file("BUILD.bazel", """
load("@rules_cc//cc:cc_library.bzl", "cc_library")

cc_library(
    name = "mbim",
    hdrs = glob({headers}),
    includes = {includes},
    copts = ["-pthread"],
    linkopts = {linkopts},
    visibility = ["//visibility:public"],
)
""".format(
        headers = repr([p + "/**/*.h" for p in includes]),
        includes = repr(includes),
        linkopts = repr([flag for flag in libs.stdout.strip().split(" ") if flag]),
    ))

_mbim_repository = repository_rule(
    implementation = _mbim_repository_impl,
    local = True,
    environ = ["PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "PKG_CONFIG_SYSROOT_DIR"],
)

def _mbim_extension_impl(_ctx):
    _mbim_repository(name = "system_mbim")

mbim_system = module_extension(implementation = _mbim_extension_impl)
