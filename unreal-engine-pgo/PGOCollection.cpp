// Copyright Amazon.com, Inc. or its affiliates. All Rights Reserved.
// SPDX-License-Identifier: Apache-2.0

// PGOCollection.cpp
//
// Console commands that start and stop Profile-Guided Optimization (PGO) profile
// collection in an instrumented Unreal Engine dedicated server on Linux.
//
// Why this is needed: a server built with -PGOProfile carries instrumentation counters,
// but the engine turns off LLVM's automatic profile writer and, as of UE 5.7, nothing in
// the engine calls its Linux collection API. Without a caller like this one, an
// instrumented server never writes a .profraw file.
//
// Usage:
//   1. Add this file to a runtime module of your game project.
//   2. Build the server with -PGOProfile, using the Shipping configuration (see Security below).
//      In builds without -PGOProfile, including the -PGOOptimize rebuild, this file compiles
//      to nothing.
//   3. Send the commands at launch with -ExecCmds="...". In non-Shipping builds you can also
//      send them at runtime by launching the server with -cmdstdin and writing the commands
//      to its standard input (see Security first):
//        PGOCollection.Start <FileName> [DurationSeconds]
//        PGOCollection.Stop
//        PGOCollection.Status
//      DurationSeconds is optional. If given, it must be a plain decimal number of seconds (no
//      units or exponents) greater than 0 and no more than 86400 (24 hours); any other value is
//      refused. Without it, collection runs until Stop or until the server shuts down.
//   4. Merge the .profraw files with the llvm-profdata from the engine's bundled clang toolchain
//      (an older system llvm-profdata may reject the format) into
//      <Project>/Platforms/<Platform>/Build/PGO/<Target>-<Platform>-<Configuration>.profdata,
//      for example LyraServer-LinuxArm64-Shipping.profdata, then rebuild with -PGOOptimize.
//      If that file is missing, the build only logs a warning and continues without PGO.
//
// Notes:
//   - The profile is written when collection stops: when DurationSeconds elapses, on Stop, or
//     when the server shuts down gracefully (for example on SIGTERM or SIGINT). A crash or a
//     forced exit (SIGKILL, or a second signal during shutdown) writes no profile.
//   - A profile written at shutdown also counts the shutdown code path. For the cleanest
//     profile, end collection with DurationSeconds or Stop.
//   - Start resets the counters, so the profile covers only the workload after Start. Commands
//     passed with -ExecCmds run after the engine starts and loads the first map, so startup is
//     never included.
//   - Profiles are written to <Project>/Saved/Profiling/PGO/. "%p" in FileName is replaced
//     with the process ID, so concurrent servers on one host write separate files. Start
//     refuses a FileName that already exists.
//   - Each Stop also leaves a placeholder profile of similar size in /tmp, written by the
//     engine to release the real file. Delete these files between runs.
//   - Shipping builds compile out logging by default. Set bUseLoggingInShipping = true in the
//     server's Target.cs to see this file's messages, including why a command was refused.
//
// Security:
//   - In every configuration except Shipping, any connected game client can run console
//     commands on the server through APlayerController::ServerExec, which the cheat manager
//     also uses. That includes these commands, so a client could stop collection early,
//     restart it (which resets the counters), or write profile files until the disk fills.
//   - Build the final PGO enabled server with the Shipping configuration, which compiles out
//     ServerExec and the cheat manager. Test builds do not. Shipping also compiles out
//     -cmdstdin, so pass the commands with -ExecCmds, which instrumented Shipping builds still
//     accept, and let DurationSeconds or a graceful shutdown write the profile.
//   - If you need a non-Shipping build (for example, to use -cmdstdin), run it only on a
//     private network that untrusted clients cannot reach.
//   - Use instrumented builds only in a test environment, not with production traffic.

#include "CoreMinimal.h"
#include "HAL/PlatformMisc.h"

// Unreal Build Tool sets ENABLE_PGO_PROFILE only for -PGOProfile (instrumented) builds.
#if ENABLE_PGO_PROFILE

#include "Containers/Ticker.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"

DEFINE_LOG_CATEGORY_STATIC(LogPGOCollection, Log, All);

namespace PGOCollection
{
	// Longest accepted DurationSeconds (24 hours). A larger value is almost certainly a typo, and a
	// timer that never fires leaves the profile unwritten until Stop or shutdown.
	static constexpr double MaxDurationSeconds = 24.0 * 60.0 * 60.0;

	// Handle for the optional timer that stops collection after a set duration.
	static FTSTicker::FDelegateHandle GAutoStopHandle;

	// Handle for the shutdown hook, registered the first time collection starts.
	static FDelegateHandle GEnginePreExitHandle;

	// Full path of the profile being collected; empty when collection is inactive.
	static FString GActiveFilePath;

	// Removes the auto-stop timer, if one is pending.
	static void CancelAutoStop()
	{
		if (GAutoStopHandle.IsValid())
		{
			FTSTicker::RemoveTicker(GAutoStopHandle);
			GAutoStopHandle.Reset();
		}
	}

	// Parses DurationSeconds. Returns false unless Text is a plain decimal number of seconds greater than 0
	// and at most MaxDurationSeconds. Input such as "abc", "30s", "inf", or "1e3" is refused instead of
	// being silently misread (atof reads "abc" as 0, "30m" as 30 seconds, and "inf" as infinity).
	static bool ParseDurationSeconds(const FString& Text, float& OutSeconds)
	{
		// IsNumeric accepts only an optional sign, digits, and at most one '.'.
		if (!FCString::IsNumeric(*Text))
		{
			return false;
		}

		// The range check also refuses "0", negative values, ".", and digit strings too long to represent.
		const double Seconds = FCString::Atod(*Text);
		if (!(Seconds > 0.0 && Seconds <= MaxDurationSeconds))
		{
			return false;
		}

		OutSeconds = static_cast<float>(Seconds);
		return true;
	}

	// Returns the full output path for FileName, or an empty string if FileName is not a plain file name.
	static FString ResolveOutputPath(FString FileName)
	{
		// Replace %p with the process ID so each server writes its own file.
		FileName.ReplaceInline(TEXT("%p"), *FString::Printf(TEXT("%u"), FPlatformProcess::GetCurrentProcessId()), ESearchCase::CaseSensitive);

		// Accept only a plain file name, so the command cannot write outside the output directory.
		if (FileName.IsEmpty() || FileName.StartsWith(TEXT(".")) || FileName.Contains(TEXT("/")) || FileName.Contains(TEXT("\\")))
		{
			return FString();
		}

		// Reject other '%' patterns, which LLVM would expand into a file name that Stop() cannot find.
		if (FileName.Contains(TEXT("%")))
		{
			return FString();
		}

		return FPaths::ConvertRelativePathToFull(FPaths::ProfilingDir() / TEXT("PGO") / FileName);
	}

	// Stops collection, writes the profile, and returns true only if a non-empty file was produced.
	static bool Stop()
	{
		CancelAutoStop();

		if (!FPlatformMisc::IsPGIActive())
		{
			UE_LOG(LogPGOCollection, Warning, TEXT("Stop ignored: no collection is active."));
			return false;
		}

		const FString FilePath = GActiveFilePath;
		GActiveFilePath.Reset();

		// This call is the only point at which the counters are written to disk.
		const bool bStopped = FPlatformMisc::StopPGOCollectionAndCloseFile();

		// Check the file itself: a missing or zero-length file is not a usable profile.
		const int64 FileSize = IFileManager::Get().FileSize(*FilePath);
		if (bStopped && FileSize > 0)
		{
			UE_LOG(LogPGOCollection, Log, TEXT("Wrote profile %s (%lld bytes)."), *FilePath, FileSize);
			return true;
		}

		UE_LOG(LogPGOCollection, Error, TEXT("Failed to write profile %s (stopped=%s, size=%lld)."),
			*FilePath, bStopped ? TEXT("true") : TEXT("false"), FileSize);
		return false;
	}

	// Writes the profile if collection is still active when the server shuts down gracefully.
	static void HandleEnginePreExit()
	{
		if (FPlatformMisc::IsPGIActive())
		{
			UE_LOG(LogPGOCollection, Log, TEXT("Server is shutting down; stopping collection."));
			Stop();
		}
	}

	// Starts collection into FileName; if DurationSeconds > 0, collection stops itself after that long.
	static bool Start(const FString& FileName, float DurationSeconds)
	{
		if (!FPlatformMisc::IsPGICapableBinary())
		{
			UE_LOG(LogPGOCollection, Error, TEXT("Start refused: this binary is not instrumented. Build with -PGOProfile."));
			return false;
		}

		if (FPlatformMisc::IsPGIActive())
		{
			UE_LOG(LogPGOCollection, Error, TEXT("Start refused: collection is already active (%s). Run PGOCollection.Stop first."), *GActiveFilePath);
			return false;
		}

		const FString FilePath = ResolveOutputPath(FileName);
		if (FilePath.IsEmpty())
		{
			UE_LOG(LogPGOCollection, Error, TEXT("Start refused: '%s' is not a plain file name (example: server-%%p.profraw)."), *FileName);
			return false;
		}

		// Refuse an existing file: the profile runtime appends when a file is reused within one process,
		// which would mix two profiles and could hide a failed write from the size check in Stop().
		if (IFileManager::Get().FileExists(*FilePath))
		{
			UE_LOG(LogPGOCollection, Error, TEXT("Start refused: %s already exists. Use a new FileName or delete the file."), *FilePath);
			return false;
		}

		// Make sure the output directory exists.
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(FilePath), /*Tree=*/true);

		// Sets the output file, resets the counters, and begins recording.
		if (!FPlatformMisc::StartNewPGOCollection(FilePath))
		{
			UE_LOG(LogPGOCollection, Error, TEXT("StartNewPGOCollection failed for %s."), *FilePath);
			return false;
		}

		GActiveFilePath = FilePath;
		if (DurationSeconds > 0.0f)
		{
			UE_LOG(LogPGOCollection, Log, TEXT("Started collection to %s; stopping after %.1f seconds."), *FilePath, DurationSeconds);
		}
		else
		{
			UE_LOG(LogPGOCollection, Log, TEXT("Started collection to %s; collecting until PGOCollection.Stop or shutdown."), *FilePath);
		}

		// Also write the profile on a graceful shutdown. Registering here, rather than during static
		// initialization, avoids depending on the order in which static objects are constructed.
		if (!GEnginePreExitHandle.IsValid())
		{
			GEnginePreExitHandle = FCoreDelegates::OnEnginePreExit.AddStatic(&HandleEnginePreExit);
		}

		// Optionally stop on a timer, so the profile is saved even if no Stop command arrives.
		if (DurationSeconds > 0.0f)
		{
			GAutoStopHandle = FTSTicker::GetCoreTicker().AddTicker(
				TEXT("PGOCollectionAutoStop"), DurationSeconds,
				[](float /*DeltaTime*/)
				{
					UE_LOG(LogPGOCollection, Log, TEXT("Duration elapsed; stopping collection."));
					Stop();
					return false; // Run once.
				});
		}

		return true;
	}
}

// PGOCollection.Start <FileName> [DurationSeconds]: begins collection, optionally stopping after DurationSeconds.
static FAutoConsoleCommand GPGOCollectionStartCmd(
	TEXT("PGOCollection.Start"),
	TEXT("Start PGO profile collection. Usage: PGOCollection.Start <FileName> [DurationSeconds]"),
	FConsoleCommandWithArgsDelegate::CreateStatic([](const TArray<FString>& Args)
	{
		if (Args.Num() < 1 || Args.Num() > 2)
		{
			UE_LOG(LogPGOCollection, Error, TEXT("Usage: PGOCollection.Start <FileName> [DurationSeconds]"));
			return;
		}

		// Without DurationSeconds, collection runs until PGOCollection.Stop or a graceful shutdown.
		float DurationSeconds = 0.0f;
		if (Args.Num() == 2 && !PGOCollection::ParseDurationSeconds(Args[1], DurationSeconds))
		{
			UE_LOG(LogPGOCollection, Error, TEXT("Start refused: DurationSeconds '%s' must be a number of seconds greater than 0 and at most %.0f. Omit it to collect until PGOCollection.Stop."),
				*Args[1], PGOCollection::MaxDurationSeconds);
			return;
		}

		PGOCollection::Start(Args[0], DurationSeconds);
	}));

// PGOCollection.Stop: ends collection and writes the profile.
static FAutoConsoleCommand GPGOCollectionStopCmd(
	TEXT("PGOCollection.Stop"),
	TEXT("Stop PGO profile collection and write the profile file."),
	FConsoleCommandDelegate::CreateStatic([]()
	{
		PGOCollection::Stop();
	}));

// PGOCollection.Status: logs whether the binary is instrumented and whether collection is active.
static FAutoConsoleCommand GPGOCollectionStatusCmd(
	TEXT("PGOCollection.Status"),
	TEXT("Report whether this binary is instrumented and whether collection is active."),
	FConsoleCommandDelegate::CreateStatic([]()
	{
		UE_LOG(LogPGOCollection, Log, TEXT("Instrumented=%s Active=%s File=%s"),
			FPlatformMisc::IsPGICapableBinary() ? TEXT("true") : TEXT("false"),
			FPlatformMisc::IsPGIActive() ? TEXT("true") : TEXT("false"),
			*PGOCollection::GActiveFilePath);
	}));

#endif // ENABLE_PGO_PROFILE
