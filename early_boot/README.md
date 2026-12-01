<!--
Copyright 2026 General Motors
All Rights Reserved
See LICENSE file for licensing information.
-->

# Early boot

Early boot is a small supervisor, built into `stagezero`, that launches a
fixed list of processes as soon as StageZero starts. It is for the processes
that have to be running before the rest of the system, and capcom in
particular, comes up.

It is enabled by giving `stagezero` an `--early_boot_config` flag. Without
the flag, `stagezero` behaves as it always has.

```
stagezero --port=6522 --early_boot_config=/etc/adastra/early_boot.pb.txt
```

| Flag | Default | Meaning |
|------|---------|---------|
| `--early_boot_config` | empty, which disables early boot | A text format `adastra.early_boot.proto.ProcessList` (see `early_boot.proto`). |
| `--early_boot_max_restart_delay_secs` | 60 | The longest wait before a process that stopped is restarted. |

Early boot runs on StageZero's coroutine scheduler, in the same thread, and
talks to StageZero as an ordinary client called `early_boot`. It connects to
`127.0.0.1` on StageZero's port, or to `--listen_address` if that is set. It
logs to `stagezero`'s stderr at `stagezero`'s `--log_level`.

## What it does

1. Reads and checks the config. `stagezero` exits if it is invalid.
2. Connects to StageZero.
3. Makes StageZero's cgroups match the config's `cgroups` with
   `SyncCgroups`.
4. Sets the `global_variables` and uploads the `global_parameters`.
5. Launches each process in turn, in the order of the config, waiting for
   each one to be running (or, for a oneshot that fails to launch, to give
   up) before launching the next. A process that notifies is running once it
   has notified.
6. Restarts any process that stops, unless it is a oneshot. The delay
   starts at a second and doubles with each restart, up to
   `--early_boot_max_restart_delay_secs`. It goes back to a second when the
   process starts.
7. On shutdown, stops all its processes, waits for them to stop and then
   stops StageZero.

## Shutdown

`stagezero` handles `SIGINT` and `SIGTERM` like this:

* The first signal starts early boot's shutdown. Once its processes have
  stopped, StageZero stops.
* The second stops StageZero immediately. StageZero kills any processes
  that are still running as it exits.
* The third kills `stagezero`.

Without early boot, the first signal stops StageZero.

If early boot loses its connection to StageZero, or can't set up the
cgroups, it shuts down in the same way.

## Config

```textproto
global_variables {
  name: "data_dir"
  value: "/var/lib/example"
  exported: true
}

global_parameters {
  name: "/greeting"
  value { string_value: "hello" }
}

cgroups {
  name: "services"
  cpu { weight: 200 }
}

processes {
  name: "message_bus"
  executable: "/opt/example/bin/message_bus"
  options {
    args: "--notify_fd=${notify_fd}"
    notify: true
    startup_timeout_secs: 10
    telemetry_shutdown: false
    daemon: true
    cgroup: "services"
  }
  stdout { where: STAGEZERO }
  stderr { where: STAGEZERO }
}

processes {
  name: "zygote"
  executable: "/opt/example/bin/zygote"
  kind: ZYGOTE
  options { daemon: true }
}

processes {
  name: "monitor"
  kind: VIRTUAL
  virtual_process {
    zygote: "zygote"
    dso: "/opt/example/lib/monitor.so"
    main_func: "ModuleMain"
  }
  options { daemon: true }
  stdout { where: CLIENT }
}
```

The top level fields of a `ProcessList` are:

| Field | Meaning |
|-------|---------|
| `processes` | The processes, in the order they are started. |
| `global_variables` | Variables set in StageZero before anything is launched. They can be used as `$name` or `${name}` in any process's `args` and `vars`, and exported ones are in every process's environment. |
| `global_parameters` | Parameters uploaded to StageZero's parameter store before anything is launched. |
| `cgroups` | Every cgroup StageZero should have, including any used only by capcom's processes. Each process's `cgroup` must be one of them. |

Each process has a `kind`:

| Kind | Launched with | Notes |
|------|---------------|-------|
| `STATIC` (the default) | `LaunchStaticProcess` | Runs `executable`. |
| `ZYGOTE` | `LaunchZygote` | Runs `executable` as a zygote, which always notifies and uses telemetry. A zygote can't be a oneshot. |
| `VIRTUAL` | `LaunchVirtualProcess` | Runs in the zygote named in `virtual_process`, which must come earlier in the list. It needs a `dso`, a `main_func` or both, and no `executable`. |

The other process fields are `options`, `stdin`, `stdout`, `stderr`,
`interactive`, `oneshot` (don't restart it), `disabled` (leave it out) and
`compute`, which is unused. An interactive process can't have `stdin`,
`stdout` or `stderr`.

A stream's `where` is one of:

| `where` | Meaning |
|---------|---------|
| `LOGGER` (the default) | The StageZero logger. Leaves `stdin` alone. |
| `STAGEZERO` | StageZero's own stream. |
| `FILE` | The file in `filename`. |
| `CLOSE` | Closed. |
| `CLIENT` | Sent to early boot, which writes it to its stdout. |

`options` mostly follow the `ProcessOptions` in `proto/config.proto`. The
differences are:

* `telemetry_shutdown` is true unless set, so StageZero first asks a
  process to shut down through its telemetry channel and waits
  `telemetry_shutdown_timeout_secs` before it uses signals. Set it to false
  for processes that don't use the StageZero telemetry library.
* The timeouts default to the StageZero client's defaults when unset.

## Sharing processes with capcom

Capcom is a separate StageZero client, and nothing stops it from stopping a
process that early boot started. Processes that capcom's subsystems also
list should therefore be daemons (`daemon: true`), in both early boot's
config and capcom's, under the same name. For a daemon:

1. StageZero doesn't kill it when the client that launched it disconnects.
2. StageZero sends its start and stop events to every client.
3. Launching a daemon with the name of a daemon that is running returns the
   running one, with `already_running` set in the `LaunchResponse`, instead
   of starting another. No start event is sent for that launch. Zygotes
   aren't shared unless both are daemons.
4. Capcom counts a daemon as running as soon as its launch says
   `already_running`, and doesn't stop daemons when their subsystem goes
   offline. If the subsystem comes back, it picks up the same process.

So when capcom starts a subsystem that lists one of early boot's daemons,
it gets early boot's process rather than a new one, and it leaves it running
when the subsystem stops. A subsystem can mix daemons and other processes;
capcom stops and starts the others as usual.

Capcom only uploads parameters to StageZero if it has some, and only syncs
cgroups if its compute has some, so it keeps early boot's global parameters
and cgroups when it has none of its own. When it does have cgroups, they
should match early boot's `cgroups`, or capcom will remove the ones it
doesn't list. StageZero never removes a cgroup that processes are still in,
or that has child cgroups.
