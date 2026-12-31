// Copyright 2024 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.
// Portions of this file are contributed by General Motors.

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "common/stream_socket.h"
#include "fido/fido.h"

ABSL_FLAG(std::string, socket, "",
          "Name of Flight Director's Unix socket.  Without this, --hostname or "
          "--port, use the combined process's socket if it is running, or "
          "else TCP to localhost");
ABSL_FLAG(std::string, hostname, "",
          "Flight Director hostname (or IP address), to use TCP");
ABSL_FLAG(int, port, 0,
          "Flight Director TCP port, or 0 for the default");

#if defined(__DAVECC_DAVEOS__)
static constexpr int kDefaultPort = 514;
#else
static constexpr int kDefaultPort = 6524;
#endif
ABSL_FLAG(std::string, subspace_socket, "/tmp/subspace",
          "Subspace server socket name");

int main(int argc, char **argv) {
  absl::ParseCommandLine(argc, argv);

  toolbelt::SocketAddress flight_addr = adastra::ServerAddress(
      absl::GetFlag(FLAGS_socket), absl::GetFlag(FLAGS_hostname),
      absl::GetFlag(FLAGS_port), adastra::kFlightSocketSuffix, kDefaultPort);

  adastra::fido::FDOApplication app(flight_addr, absl::GetFlag(FLAGS_subspace_socket));
  app.Run();
}
