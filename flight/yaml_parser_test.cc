// Copyright 2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "flight/yaml_parser.h"
#include "flight/flight_director.h"
#include "proto/flight.pb.h"

#include "proto/text_format.h"
#if !defined(ADASTRA_USE_PHASER)
#include <google/protobuf/util/message_differencer.h>
#endif
#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace adastra::flight {
namespace {

#if !defined(ADASTRA_USE_PHASER)
using google::protobuf::util::MessageDifferencer;
#endif

TEST(YamlParserTest, ParityWithTextFormatFullGraph) {
  const std::string pbtxt = R"(
compute {
  name: "localhost"
  ip_addr: "127.0.0.1"
  port: 6522
  cgroups {
    name: "high"
    type: CG_DOMAIN
    cpuset {
      cpus: "0-1"
      partition: P_ROOT
      subtree_control: SUBTREE_ENABLE
    }
    cpu {
      weight: 200
      uclamp_min: 0.25
      uclamp_max: 0.9
      subtree_control: SUBTREE_DEFAULT
    }
    memory {
      high: 1048576
      max: 2097152
      oom_group: 1
    }
    io {
      weight: 100
      max: "8:0 rbps=1048576"
    }
    pid {
      max: 64
    }
    rdma {
      device {
        name: "mlx5_0"
        hca_handle: 2
        hca_object: 100
      }
    }
  }
}

subsystem {
  name: "subspace"
  static_process {
    name: "subspace_server"
    executable: "${runfiles_dir}/subspace+/server/${name}"
    compute: "localhost"
    options {
      description: "Subspace IPC server"
      args: "--socket=${subspace_socket}"
      args: "--local=true"
      vars {
        name: "FOO"
        value: "bar"
        exported: true
      }
      notify: true
      startup_timeout_secs: 5
      sigint_shutdown_timeout_secs: 2
      sigterm_shutdown_timeout_secs: 10
      cgroup: "high"
      daemon: false
    }
    stdin {
      where: CLOSE
    }
    stdout {
      where: FILE
      filename: "/tmp/subspace.out"
      tty: false
    }
    stderr {
      where: SYSLOG
    }
  }
  critical: true
  max_restarts: 3
}

subsystem {
  name: "standard_zygote"
  zygote {
    name: "standard_zygote"
    executable: "${runfiles_dir}/_main/stagezero/zygote/${name}"
    options {
      notify: true
      virtual_process_user: "nobody"
      virtual_process_group: "nogroup"
    }
    stdin { where: STAGEZERO }
    stdout { where: STAGEZERO }
    stderr { where: STAGEZERO }
  }
  critical: true
}

subsystem {
  name: "camera"
  module {
    name: "camera_left"
    zygote: "standard_zygote"
    dso: "${runfiles_dir}/_main/robot/vision/camera.so"
    main_func: "CameraMain"
    disabled: false
    options {
      vars {
        name: "camera_name"
        value: "left"
      }
      sigint_shutdown_timeout_secs: 2
      sigterm_shutdown_timeout_secs: 10
    }
    stdout { where: LOGGER }
    stderr { where: LOGGER }
  }
  dep: "subspace"
  arg: "--verbose"
  var {
    name: "CAM_MODE"
    value: "stereo"
  }
}

autostart: "subspace"
autostart: "standard_zygote"
interface: "camera"
var {
  name: "subspace_socket"
  value: "/tmp/subspace"
}
)";

  const std::string yaml = R"(
---
# Compute definition with cgroups
compute:
  - name: localhost
    ip_addr: "127.0.0.1"
    port: 6522
    cgroups:
      - name: high
        type: CG_DOMAIN
        cpuset:
          cpus: "0-1"
          partition: P_ROOT
          subtree_control: SUBTREE_ENABLE
        cpu:
          weight: 200
          uclamp_min: 0.25
          uclamp_max: 0.9
          subtree_control: SUBTREE_DEFAULT
        memory:
          high: 1048576
          max: 2097152
          oom_group: 1
        io:
          weight: 100
          max: "8:0 rbps=1048576"
        pid:
          max: 64
        rdma:
          device:
            - name: mlx5_0
              hca_handle: 2
              hca_object: 100

subsystem:
  - name: subspace
    static_process:
      - name: subspace_server
        executable: "${runfiles_dir}/subspace+/server/${name}"
        compute: localhost
        options:
          description: Subspace IPC server
          args:
            - "--socket=${subspace_socket}"
            - "--local=true"
          vars:
            - name: FOO
              value: bar
              exported: true
          notify: true
          startup_timeout_secs: 5
          sigint_shutdown_timeout_secs: 2
          sigterm_shutdown_timeout_secs: 10
          cgroup: high
          daemon: false
        stdin:
          where: CLOSE
        stdout:
          where: FILE
          filename: /tmp/subspace.out
          tty: false
        stderr:
          where: SYSLOG
    critical: true
    max_restarts: 3

  - name: standard_zygote
    zygote:
      - name: standard_zygote
        executable: "${runfiles_dir}/_main/stagezero/zygote/${name}"
        options:
          notify: true
          virtual_process_user: nobody
          virtual_process_group: nogroup
        stdin: { where: STAGEZERO }
        stdout: { where: STAGEZERO }
        stderr: { where: STAGEZERO }
    critical: true

  - name: camera
    module:
      - name: camera_left
        zygote: standard_zygote
        dso: "${runfiles_dir}/_main/robot/vision/camera.so"
        main_func: CameraMain
        disabled: false
        options:
          vars:
            - { name: camera_name, value: left }
          sigint_shutdown_timeout_secs: 2
          sigterm_shutdown_timeout_secs: 10
        stdout: { where: LOGGER }
        stderr: { where: LOGGER }
    dep: [subspace]
    arg:
    - "--verbose"
    var:
      - name: CAM_MODE
        value: stereo

autostart:
  - subspace
  - standard_zygote
interface: camera
var:
  - name: subspace_socket
    value: /tmp/subspace
...
)";

  proto::SubsystemGraph expected;
  ASSERT_TRUE(adastra::ParseTextFormat(pbtxt, &expected).ok());

  proto::SubsystemGraph actual;
  absl::Status status = ParseYamlToProto(yaml, &actual);
  ASSERT_TRUE(status.ok()) << status;

#if defined(ADASTRA_USE_PHASER)
  EXPECT_EQ(expected.SerializeAsString(), actual.SerializeAsString());
#else
  std::string diff;
  MessageDifferencer differ;
  differ.ReportDifferencesToString(&diff);
  EXPECT_TRUE(differ.Compare(expected, actual)) << diff;
#endif
}

TEST(YamlParserTest, EmptyAndCommentOnlyDocument) {
  proto::SubsystemGraph graph;
  EXPECT_TRUE(ParseYamlToProto("", &graph).ok());
  EXPECT_EQ(graph.subsystem_size(), 0);

  EXPECT_TRUE(ParseYamlToProto("# just a comment\n\n  # another\n", &graph).ok());
  EXPECT_EQ(graph.subsystem_size(), 0);
}

TEST(YamlParserTest, QuotedStringsAndBlockScalars) {
  const std::string yaml = R"(
var:
  - name: "escaped"
    value: "line1\nline2\t\"quoted\"\\"
  - name: 'single'
    value: 'it''s fine'
  - name: literal
    value: |-
      hello
      world
  - name: folded
    value: >-
      foo
      bar
)";
  proto::SubsystemGraph graph;
  absl::Status status = ParseYamlToProto(yaml, &graph);
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_EQ(graph.var_size(), 4);
  EXPECT_EQ(graph.var(0).value(), "line1\nline2\t\"quoted\"\\");
  EXPECT_EQ(graph.var(1).value(), "it's fine");
  EXPECT_EQ(graph.var(2).value(), "hello\nworld");
  EXPECT_EQ(graph.var(3).value(), "foo bar");
}

TEST(YamlParserTest, RejectsUnknownField) {
  proto::SubsystemGraph graph;
  absl::Status status = ParseYamlToProto("unknown_key: 123\n", &graph);
  EXPECT_FALSE(status.ok());
}

TEST(YamlParserTest, RejectsInvalidEnum) {
  const std::string yaml = R"(
subsystem:
  - name: s
    static_process:
      - name: p
        executable: /bin/true
        stdout:
          where: NOT_A_DISPOSITION
)";
  proto::SubsystemGraph graph;
  EXPECT_FALSE(ParseYamlToProto(yaml, &graph).ok());
}

TEST(YamlParserTest, RejectsInvalidTypesAndSyntax) {
  proto::SubsystemGraph graph;
  EXPECT_FALSE(ParseYamlToProto("compute:\n  - port: not_a_number\n", &graph).ok());
  EXPECT_FALSE(ParseYamlToProto("subsystem:\n  - critical: maybe\n", &graph).ok());
  EXPECT_FALSE(ParseYamlToProto("subsystem:\n\t- name: tabbed\n", &graph).ok());
  EXPECT_FALSE(ParseYamlToProto("var:\n  - name: \"unterminated\n", &graph).ok());
  EXPECT_FALSE(ParseYamlToProto("interface: [a, b\n", &graph).ok());
  EXPECT_FALSE(ParseYamlToProto("- just_a_list\n", &graph).ok());
}

TEST(YamlParserTest, SimultaneousYamlAndPbTxtInFlightDirector) {
  std::filesystem::path root =
      std::filesystem::path(getenv("TEST_TMPDIR")) / "flight_mixed_test";
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / "core");
  std::filesystem::create_directories(root / "apps");

  // Compute + base subsystem in .pb.txt
  {
    std::ofstream(root / "core" / "base.pb.txt") << R"(
compute {
  name: "localhost"
  ip_addr: "127.0.0.1"
  port: 6522
}
subsystem {
  name: "base_sub"
  static_process {
    name: "base_proc"
    executable: "/bin/true"
    compute: "localhost"
  }
}
autostart: "base_sub"
)";
  }

  // Dependent subsystem in .yaml
  {
    std::ofstream(root / "apps" / "app.yaml") << R"(
subsystem:
  - name: yaml_app
    static_process:
      - name: app_proc
        executable: /bin/true
        compute: localhost
        stdout:
          where: LOGGER
    dep:
      - base_sub
interface:
  - yaml_app
)";
  }

  co::CoroutineScheduler scheduler;
  FlightDirector director(scheduler, toolbelt::InetAddress("127.0.0.1", 0),
                          toolbelt::InetAddress("127.0.0.1", 1), root.string(),
                          "error", /*log_to_output=*/false, /*notify_fd=*/-1);
  // Start() binds the socket, loads all .pb.txt and .yaml graphs, and checks
  // for dependency loops.
  absl::Status status = director.Start();
  EXPECT_TRUE(status.ok()) << status;

  std::filesystem::remove_all(root);
}

TEST(YamlParserTest, DomNestedSequencesAndMappings) {
  const std::string yaml = R"(
matrix:
  - - a
    - b
  - - c
    - d
nested:
  empty_key:
  null_val: null
  tilde_val: ~
  hash_in_value: foo#bar # trailing comment
  "quoted:key": 'val''ue'
)";
  absl::StatusOr<YamlNode> root = ParseYaml(yaml);
  ASSERT_TRUE(root.ok()) << root.status();
  ASSERT_TRUE(root->IsMapping());
  ASSERT_EQ(root->mapping.size(), 2u);

  const YamlNode &matrix = root->mapping[0].second;
  ASSERT_TRUE(matrix.IsSequence());
  ASSERT_EQ(matrix.sequence.size(), 2u);
  ASSERT_TRUE(matrix.sequence[0].IsSequence());
  EXPECT_EQ(matrix.sequence[0].sequence[0].scalar, "a");
  EXPECT_EQ(matrix.sequence[0].sequence[1].scalar, "b");
  ASSERT_TRUE(matrix.sequence[1].IsSequence());
  EXPECT_EQ(matrix.sequence[1].sequence[0].scalar, "c");
  EXPECT_EQ(matrix.sequence[1].sequence[1].scalar, "d");

  const YamlNode &nested = root->mapping[1].second;
  ASSERT_TRUE(nested.IsMapping());
  ASSERT_EQ(nested.mapping.size(), 5u);
  EXPECT_TRUE(nested.mapping[0].second.IsNull());
  EXPECT_TRUE(nested.mapping[1].second.IsNull());
  EXPECT_TRUE(nested.mapping[2].second.IsNull());
  EXPECT_EQ(nested.mapping[3].second.scalar, "foo#bar");
  EXPECT_EQ(nested.mapping[4].first, "quoted:key");
  EXPECT_EQ(nested.mapping[4].second.scalar, "val'ue");
}

TEST(YamlParserTest, MultiLineFlowCollections) {
  const std::string yaml = R"(
var: [
  {
    name: a,
    value: "1",
  },
  { name: b, value: "2" }
]
interface: [
  sub1,
  sub2,
]
)";
  proto::SubsystemGraph graph;
  absl::Status status = ParseYamlToProto(yaml, &graph);
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_EQ(graph.var_size(), 2);
  EXPECT_EQ(graph.var(0).name(), "a");
  EXPECT_EQ(graph.var(0).value(), "1");
  EXPECT_EQ(graph.var(1).name(), "b");
  EXPECT_EQ(graph.var(1).value(), "2");
  ASSERT_EQ(graph.interface_size(), 2);
  EXPECT_EQ(graph.interface(0), "sub1");
  EXPECT_EQ(graph.interface(1), "sub2");
}

TEST(YamlParserTest, CrlfAndHexEscapesAndBlockScalarChomping) {
  const std::string yaml =
      "var:\r\n"
      "  - name: hex\r\n"
      "    value: \"\\x41\\x42\"\r\n"
      "  - name: clip\r\n"
      "    value: |\r\n"
      "      line1\r\n"
      "      line2\r\n"
      "  - name: keep\r\n"
      "    value: |+\r\n"
      "      line1\r\n"
      "\r\n";
  proto::SubsystemGraph graph;
  absl::Status status = ParseYamlToProto(yaml, &graph);
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_EQ(graph.var_size(), 3);
  EXPECT_EQ(graph.var(0).value(), "AB");
  EXPECT_EQ(graph.var(1).value(), "line1\nline2\n");
  EXPECT_EQ(graph.var(2).value(), "line1\n\n");
}

TEST(YamlParserTest, EnumByNumber) {
  const std::string yaml = R"(
subsystem:
  - name: s
    static_process:
      - name: p
        executable: /bin/true
        stdout:
          where: 4
)";
  proto::SubsystemGraph graph;
  absl::Status status = ParseYamlToProto(yaml, &graph);
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_EQ(graph.subsystem_size(), 1);
  EXPECT_EQ(graph.subsystem(0).static_process(0).stdout().where(),
            proto::Stream::SYSLOG);
}

TEST(YamlParserTest, RejectsExcessiveNesting) {
  // Flow collections nested far beyond any real config must be an error,
  // not a stack overflow.
  std::string flow = "var: ";
  flow.append(1000, '[');
  proto::SubsystemGraph graph;
  EXPECT_FALSE(ParseYamlToProto(flow, &graph).ok());

  // Same for block indentation.
  std::string block;
  for (int i = 0; i < 300; ++i) {
    block.append(2 * i, ' ');
    block.append("a:\n");
  }
  EXPECT_FALSE(ParseYamlToProto(block, &graph).ok());
}

TEST(YamlParserTest, LoadsRobotAndTestdataMixedConfigs) {
  for (const char *dir : {"robot/flight", "testdata/flight"}) {
    co::CoroutineScheduler scheduler;
    FlightDirector director(scheduler, toolbelt::InetAddress("127.0.0.1", 0),
                            toolbelt::InetAddress("127.0.0.1", 1), dir,
                            "error", /*log_to_output=*/false, /*notify_fd=*/-1);
    absl::Status status = director.Start();
    EXPECT_TRUE(status.ok()) << "Failed loading " << dir << ": " << status;
  }
}

} // namespace
} // namespace adastra::flight
