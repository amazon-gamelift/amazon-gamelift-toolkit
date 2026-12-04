# Profile-Guided Optimization for Unreal Engine Dedicated Servers on Linux

Profile-Guided Optimization (PGO) is a three-step build process. First you build an instrumented
server. Then you run it under a representative workload to record a profile. Last, you rebuild the
server with that profile, so the compiler can use the recorded branch and call frequencies to guide
inlining, code layout, and hot/cold splitting.

Unreal Engine supports PGO through the `-PGOProfile` and `-PGOOptimize` build flags. On Linux, though,
an instrumented server never writes a profile by itself. The engine turns off LLVM's automatic
profile writer, and nothing in the engine calls its Linux collection API. This sample adds
[`PGOCollection.cpp`](./PGOCollection.cpp). The file registers console commands that start and stop
profile collection, so you can record profiles from servers you launch with your own scripts or
load-test harness.

## Requirements

* Unreal Engine 5.7, built from source. The sample was written and tested against UE 5.7 and should
  work with newer versions.
* A dedicated server target that builds for Linux or LinuxArm64.
* `llvm-profdata` from the same clang toolchain that Unreal Engine uses for your build. An older
  system `llvm-profdata` may reject the profile format.

## Setup

Add `PGOCollection.cpp` to any runtime module of your game project, such as the primary game module.
It needs no other code changes. In builds without `-PGOProfile`, including the final `-PGOOptimize`
build, the file compiles to nothing.

## Console commands

| Command | Description |
| ------- | ----------- |
| `PGOCollection.Start <FileName> [DurationSeconds]` | Resets the counters and starts recording to `<Project>/Saved/Profiling/PGO/<FileName>`. If you give `DurationSeconds`, collection stops on its own after that many seconds. |
| `PGOCollection.Stop` | Stops collection and writes the profile. |
| `PGOCollection.Status` | Logs whether the binary is instrumented, whether collection is active, and the output file. |

* `FileName` must be a plain file name, with no path. `%p` in the name is replaced with the process
  ID, so concurrent servers on one host write separate files. `Start` refuses a file that already
  exists.
* `DurationSeconds` must be a plain decimal number greater than 0 and no more than 86400 (24 hours).
  `Start` refuses any other value, such as `30s` or `inf`.

## Usage

1. Build an instrumented server with `-PGOProfile`, using the Shipping configuration (see
   [Security](#security)). `-PGOProfile` turns on ThinLTO automatically.

   ```
   RunUAT BuildCookRun -project=/path/to/MyGame.uproject -noP4 \
     -server -noclient -serverplatform=LinuxArm64 -serverconfig=Shipping \
     -build -cook -stage -pak -compressed \
     -archive -archivedirectory=/path/to/output/instrumented \
     -ubtargs="-PGOProfile"
   ```

1. Launch the instrumented server under a representative workload, and start collection with
   `-ExecCmds`:

   ```
   ./MyGameServer -ExecCmds="PGOCollection.Start server-%p.profraw 600"
   ```

   Commands passed with `-ExecCmds` run after the engine starts and loads the first map, so startup is
   not included in the profile. The profile is written when `DurationSeconds` elapses, on
   `PGOCollection.Stop`, or when the server shuts down gracefully, for example on `SIGTERM` or
   `SIGINT`. A crash or a forced exit (`SIGKILL`) writes no profile. A profile written at shutdown also
   includes the shutdown code path, so for the cleanest profile, end collection with `DurationSeconds`.

1. Merge the `.profraw` files from `<Project>/Saved/Profiling/PGO/` into
   `<Project>/Platforms/<Platform>/Build/PGO/<Target>-<Platform>-<Configuration>.profdata`:

   ```
   llvm-profdata merge \
     -output=/path/to/MyGame/Platforms/LinuxArm64/Build/PGO/MyGameServer-LinuxArm64-Shipping.profdata \
     /path/to/MyGame/Saved/Profiling/PGO/server-*.profraw
   ```

1. Rebuild with `-PGOOptimize`:

   ```
   RunUAT BuildCookRun -project=/path/to/MyGame.uproject -noP4 \
     -server -noclient -serverplatform=LinuxArm64 -serverconfig=Shipping \
     -build -cook -stage -pak -compressed \
     -archive -archivedirectory=/path/to/output/optimized \
     -ubtargs="-PGOOptimize"
   ```

   If the `.profdata` file is missing or misnamed, the build only logs a warning and continues
   without PGO. Check the build log.

## Notes

* Shipping builds compile out logging by default. To see the sample's messages, including why a
  command was refused, set `bUseLoggingInShipping = true` in the server's `Target.cs`.
* Each `PGOCollection.Stop` also leaves a placeholder profile in `/tmp`, which the engine writes to
  release the real file. Delete these files between runs.
* Rerun the profiling step as your game changes, so the profile keeps matching the code you ship.

## Security

* In every configuration except Shipping, connected game clients can run console commands on the
  server through `APlayerController::ServerExec`, which the cheat manager also uses. That includes
  these commands. A client could stop collection early, restart it, which resets the counters, or
  write profile files until the disk fills.
* Build the instrumented server with the Shipping configuration, which compiles out `ServerExec` and
  the cheat manager. Test builds do not. Shipping also compiles out `-cmdstdin`, so pass the commands
  with `-ExecCmds` and let `DurationSeconds` or a graceful shutdown write the profile.
* If you need a non-Shipping build, for example to send commands at runtime through `-cmdstdin`, run
  it only on a private network that untrusted clients cannot reach.
* Use instrumented builds only in a test environment, never with production traffic.

## License

This sample is licensed under the Apache-2.0 License. See the SPDX header in
[`PGOCollection.cpp`](./PGOCollection.cpp).
