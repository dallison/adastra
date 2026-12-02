// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "fido/fido.h"

ABSL_FLAG(std::string, hostname, "localhost",
          "Flight Director hostname (or IP address)");
#if defined(__DAVECC_DAVEOS__)
ABSL_FLAG(int, port, 514, "Flight Director listening port");
#else
ABSL_FLAG(int, port, 6524, "Flight Director listening port");
#endif
ABSL_FLAG(std::string, subspace_socket, "/tmp/subspace",
          "Subspace server socket name");

int main(int argc, char **argv) {
  absl::ParseCommandLine(argc, argv);

  toolbelt::InetAddress flight_addr(absl::GetFlag(FLAGS_hostname),
                                    absl::GetFlag(FLAGS_port));

  adastra::fido::FDOApplication app(flight_addr, absl::GetFlag(FLAGS_subspace_socket));
  app.Run();
}
