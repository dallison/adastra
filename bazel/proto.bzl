"""C++ protobuf messages from either Google's protobuf or Phaser."""

load("@com_google_protobuf//bazel:cc_proto_library.bzl", "cc_proto_library")
load("@phaser//phaser:phaser_library.bzl", "phaser_library")
load("@rules_cc//cc:cc_library.bzl", "cc_library")

def adastra_phaser_library(name, deps, add_namespace = ""):
    """Phaser messages that need neither libprotobuf nor protoc.

    Phaser generates code for everything that deps import, so protos that
    import each other must share one library.  Two libraries that both reach a
    proto would define its messages twice.

    Args:
        name: name of the library.
        deps: proto_library targets.
        add_namespace: namespace to add inside each proto's package.
    """
    phaser_library(
        name = name,
        add_namespace = add_namespace,
        # The bank finds message types by name, which needs libprotobuf.
        bank = False,
        direct_header_symlinks = False,
        ros = False,
        deps = deps,
    )

def adastra_cc_proto_library(name, proto, src, phaser):
    """Messages from the library chosen by //:protobuf_library.

    The header is included as <package>/<src>.pb.h with either library.

    Args:
        name: name of the library.
        proto: the proto_library.
        src: the .proto file in proto, relative to this package.
        phaser: the adastra_phaser_library that has proto in its deps.
    """
    cc_proto_library(
        name = name + "_google",
        tags = ["manual"],
        deps = [proto],
    )

    path = native.package_name() + "/" + src.removesuffix(".proto")
    phaser_label = native.package_relative_label(phaser)
    native.genrule(
        name = name + "_phaser_header",
        outs = ["_phaser/%s.pb.h" % path],
        cmd = "printf '#pragma once\\n#include \"%s/%s/%s.phaser.h\"\\n' > $@" % (
            phaser_label.package,
            phaser_label.name,
            path,
        ),
        tags = ["manual"],
    )
    cc_library(
        name = name + "_phaser",
        hdrs = [name + "_phaser_header"],
        strip_include_prefix = "_phaser",
        tags = ["manual"],
        deps = [phaser],
    )

    native.alias(
        name = name,
        actual = select({
            "//:use_phaser": name + "_phaser",
            "//conditions:default": name + "_google",
        }),
    )
