#include "GhostFixesCommands.h"

#include "Buildables/FGBuildableElevator.h"
#include "Buildables/FGBuildablePipeline.h"
#include "Command/CommandSender.h"
#include "Components/CapsuleComponent.h"
#include "Engine/GameInstance.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FGBuildablePipelineFlowIndicator.h"
#include "FGCharacterPlayer.h"
#include "FGElevatorCabin.h"
#include "FGGameMode.h"
#include "FGPlayerController.h"
#include "FGSaveSession.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "HAL/PlatformTime.h"
#include "Modules/ModuleManager.h"
#include "Server/FGDSAuthenticationTypes.h"
#include "TimerManager.h"
#include "UObject/UnrealType.h"

IMPLEMENT_MODULE(FDefaultModuleImpl, GhostFixes)

DEFINE_LOG_CATEGORY_STATIC(LogGhostFixes, Log, All);

namespace
{
    constexpr TCHAR VanillaCabinClass[] =
        TEXT("/Game/FactoryGame/Buildable/Factory/Elevator/BP_ElevatorCabin.BP_ElevatorCabin_C");
    constexpr TCHAR VanillaPipeIndicatorClass[] = TEXT(
        "/Game/FactoryGame/Buildable/Factory/Pipeline/FlowIndicator/Build_PipelineFlowIndicator.Build_PipelineFlowIndicator_C");

    struct FGhostCandidates
    {
        TArray<TWeakObjectPtr<AFGElevatorCabin>> Cabins;
        TArray<TWeakObjectPtr<AFGBuildablePipelineFlowIndicator>> PipeIndicators;
    };

    struct FPlayerRecovery
    {
        FBox ExitBounds;
        double CabinFloorZ;
    };

    bool IsWorldReady(const UWorld* World)
    {
        // The game restores saves in InitGameState, before world BeginPlay.
        return World && World->IsGameWorld() && World->GetNetMode() != NM_Client
            && World->GetAuthGameMode<AFGGameMode>() && World->AreActorsInitialized()
            && World->HasBegunPlay() && !World->bIsTearingDown;
    }

    bool IsVanillaCabinWithoutOwner(const AFGElevatorCabin* Cabin)
    {
        return IsValid(Cabin) && !Cabin->IsActorBeingDestroyed() && Cabin->HasAuthority()
            && Cabin->GetClass()->GetPathName() == VanillaCabinClass
            && !IsValid(Cabin->GetOwningElevator());
    }

    TArray<TWeakObjectPtr<AFGElevatorCabin>> FindSuspectCabins(UWorld* World)
    {
        TSet<const AFGElevatorCabin*> ReferencedCabins;
        for (TActorIterator<AFGBuildableElevator> Shaft(World); Shaft; ++Shaft)
        {
            ReferencedCabins.Add(Shaft->GetElevatorCabin());
        }

        TArray<TWeakObjectPtr<AFGElevatorCabin>> Suspects;
        for (TActorIterator<AFGElevatorCabin> Cabin(World); Cabin; ++Cabin)
        {
            if (!ReferencedCabins.Contains(*Cabin) && IsVanillaCabinWithoutOwner(*Cabin))
            {
                Suspects.Emplace(*Cabin);
            }
        }
        return Suspects;
    }

    bool HasShaftReference(UWorld* World, const AFGElevatorCabin* Cabin)
    {
        for (TActorIterator<AFGBuildableElevator> Shaft(World); Shaft; ++Shaft)
        {
            if (Shaft->GetElevatorCabin() == Cabin)
            {
                return true;
            }
        }
        return false;
    }

    const FObjectProperty* FindIndicatorOwnerProperty()
    {
        // FactoryGame exposes the pipe's indicator getter. The indicator's reverse link is a private UPROPERTY.
        const FObjectProperty* Property = FindFProperty<FObjectProperty>(
            AFGBuildablePipelineFlowIndicator::StaticClass(), TEXT("mOwningPipeline"));
        return Property && Property->PropertyClass == AFGBuildablePipeline::StaticClass() ? Property : nullptr;
    }

    bool IsVanillaIndicatorWithoutOwner(const AFGBuildablePipelineFlowIndicator* Indicator,
        const FObjectProperty& OwnerProperty)
    {
        return IsValid(Indicator) && !Indicator->IsActorBeingDestroyed() && Indicator->HasAuthority()
            && Indicator->GetClass()->GetPathName() == VanillaPipeIndicatorClass
            && !IsValid(OwnerProperty.GetObjectPropertyValue_InContainer(Indicator))
            && !IsValid(Indicator->GetOwner()) && !IsValid(Indicator->GetAttachParentActor());
    }

    TArray<TWeakObjectPtr<AFGBuildablePipelineFlowIndicator>> FindSuspectPipeIndicators(UWorld* World,
        const FObjectProperty& OwnerProperty)
    {
        TSet<const AFGBuildablePipelineFlowIndicator*> ReferencedIndicators;
        for (TActorIterator<AFGBuildablePipeline> Pipe(World); Pipe; ++Pipe)
        {
            ReferencedIndicators.Add(Pipe->GetFlowIndicator());
        }

        TArray<TWeakObjectPtr<AFGBuildablePipelineFlowIndicator>> Suspects;
        for (TActorIterator<AFGBuildablePipelineFlowIndicator> Indicator(World); Indicator; ++Indicator)
        {
            if (!ReferencedIndicators.Contains(*Indicator) && IsVanillaIndicatorWithoutOwner(*Indicator, OwnerProperty))
            {
                Suspects.Emplace(*Indicator);
            }
        }
        return Suspects;
    }

    bool HasPipeReference(UWorld* World, const AFGBuildablePipelineFlowIndicator* Indicator)
    {
        for (TActorIterator<AFGBuildablePipeline> Pipe(World); Pipe; ++Pipe)
        {
            if (Pipe->GetFlowIndicator() == Indicator)
            {
                return true;
            }
        }
        return false;
    }

    bool IsPlayerInCabinArea(const AFGCharacterPlayer& Player, const AFGElevatorCabin& Cabin, const FBox& CabinBounds)
    {
        if (const UPrimitiveComponent* Base = Player.GetMovementBase(); Base && Base->GetOwner() == &Cabin)
        {
            return true;
        }

        const UCapsuleComponent& Capsule = *Player.GetCapsuleComponent();
        const double Radius = Capsule.GetScaledCapsuleRadius();
        const FVector CapsuleExtent(Radius, Radius, Capsule.GetScaledCapsuleHalfHeight());
        return CabinBounds.ExpandBy(CapsuleExtent).IsInsideOrOn(Player.GetActorLocation());
    }

    FBox GetExitBounds(UWorld* World, const AFGElevatorCabin& Cabin, FBox Bounds)
    {
        constexpr double SharedFootprintTolerance = 100.0;
        const FVector CabinLocation = Cabin.GetActorLocation();
        for (TActorIterator<AFGBuildableElevator> Shaft(World); Shaft; ++Shaft)
        {
            if (FVector::DistSquared2D(Shaft->GetActorLocation(), CabinLocation) > FMath::Square(SharedFootprintTolerance))
            {
                continue;
            }

            // A replacement shaft can share the orphan's footprint while its cabin is at another floor.
            Bounds += Shaft->GetComponentsBoundingBox();
            if (const AFGElevatorCabin* LinkedCabin = Shaft->GetElevatorCabin(); IsValid(LinkedCabin))
            {
                Bounds += LinkedCabin->GetComponentsBoundingBox();
            }
        }
        return Bounds;
    }

    bool TryMoveToGround(AFGCharacterPlayer& Player, const FBox& ExcludedFootprint, const FVector& GroundHint)
    {
        constexpr double FloorProbeRise = 110.0;
        constexpr double FloorProbeDrop = 140.0;
        constexpr double FloorClearance = 4.0;

        UWorld& World = *Player.GetWorld();
        UCharacterMovementComponent& Movement = *Player.GetCharacterMovement();
        const UCapsuleComponent& Capsule = *Player.GetCapsuleComponent();
        const ECollisionChannel Channel = Capsule.GetCollisionObjectType();
        const FCollisionQueryParams Query(SCENE_QUERY_STAT(ElevatorCabinRecovery), false, &Player);
        const FCollisionResponseParams Response(Capsule.GetCollisionResponseToChannels());

        const FVector ProbeStart = GroundHint + FVector(0, 0, FloorProbeRise);
        const FVector ProbeEnd = GroundHint - FVector(0, 0, FloorProbeDrop);
        FHitResult Floor;
        if (!World.LineTraceSingleByChannel(Floor, ProbeStart, ProbeEnd, Channel, Query, Response)
            || Floor.bStartPenetrating || !Movement.IsWalkable(Floor)
            || Cast<AFGElevatorCabin>(Floor.GetActor()) || Cast<AFGBuildableElevator>(Floor.GetActor())
            || ExcludedFootprint.IsInsideOrOnXY(Floor.ImpactPoint))
        {
            return false;
        }

        const FVector Destination = Floor.ImpactPoint + FVector(0, 0, Capsule.GetScaledCapsuleHalfHeight() + FloorClearance);
        if (World.OverlapBlockingTestByChannel(Destination, FQuat::Identity, Channel,
                Capsule.GetCollisionShape(), Query, Response)
            || !Player.TeleportTo(Destination, Player.GetActorRotation(), false, false))
        {
            return false;
        }

        Movement.StopMovementImmediately();
        Player.SetIsInUnsafeLoadLocation(false);
        return true;
    }

    bool TryRecoverPlayer(AFGCharacterPlayer& Player, const FPlayerRecovery& Recovery)
    {
        constexpr double FootprintClearance = 10.0;
        constexpr double NearProbeOffset = 70.0;
        constexpr double FarProbeOffset = 230.0;
        constexpr double MaxSafePositionDistance = 2500.0;
        constexpr double MaxSafePositionHeightDifference = 5000.0;
        constexpr int32 ProbeDirections[][2] = {
            {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {1, -1}, {-1, 1}, {-1, -1}
        };

        const UCapsuleComponent& Capsule = *Player.GetCapsuleComponent();
        const double Radius = Capsule.GetScaledCapsuleRadius();
        const FVector Feet = Player.GetActorLocation() - FVector(0, 0, Capsule.GetScaledCapsuleHalfHeight());
        const FBox ExcludedFootprint = Recovery.ExitBounds.ExpandBy(Radius + FootprintClearance);
        const FVector Center = Recovery.ExitBounds.GetCenter();
        const FVector Extent = Recovery.ExitBounds.GetExtent();
        for (const double FloorZ : {Feet.Z, Recovery.CabinFloorZ})
        {
            for (const double Offset : {Radius + NearProbeOffset, Radius + FarProbeOffset})
            {
                for (const auto& Direction : ProbeDirections)
                {
                    const FVector GroundHint(Center.X + Direction[0] * (Extent.X + Offset),
                        Center.Y + Direction[1] * (Extent.Y + Offset), FloorZ);
                    if (TryMoveToGround(Player, ExcludedFootprint, GroundHint))
                    {
                        return true;
                    }
                }
            }
        }

        // The last safe position can be on a moving platform or too far from the elevator.
        const FVector LastSafe = Player.GetLastSafePlayerPosition();
        return !LastSafe.ContainsNaN() && !LastSafe.IsNearlyZero()
            && FVector::DistSquared2D(Feet, LastSafe) <= FMath::Square(MaxSafePositionDistance)
            && FMath::Abs(Feet.Z - LastSafe.Z) <= MaxSafePositionHeightDifference
            && TryMoveToGround(Player, ExcludedFootprint, LastSafe);
    }

    FString DescribeActor(const AActor& Actor)
    {
        const FVector Position = Actor.GetActorLocation();
        return FString::Printf(TEXT("%s at X %.2f, Y %.2f, Z %.2f"),
            *Actor.GetName(), Position.X, Position.Y, Position.Z);
    }

    void Report(UCommandSender* Sender, const FString& Message)
    {
        UE_LOG(LogGhostFixes, Display, TEXT("%s"), *Message);
        if (Sender)
        {
            Sender->SendChatMessage(Message);
        }
    }

    FGhostCandidates ScanGhosts(UWorld* World, UCommandSender* Sender, const FObjectProperty* OwnerProperty)
    {
        FGhostCandidates Suspects;
        Suspects.Cabins = FindSuspectCabins(World);
        for (const TWeakObjectPtr<AFGElevatorCabin>& Suspect : Suspects.Cabins)
        {
            if (const AFGElevatorCabin* Cabin = Suspect.Get())
            {
                Report(Sender, FString::Printf(TEXT("Suspect cabin: %s"), *DescribeActor(*Cabin)));
            }
        }
        Report(Sender, FString::Printf(TEXT("Elevator scan found %d suspect cabin(s)."), Suspects.Cabins.Num()));

        if (!OwnerProperty)
        {
            Report(Sender, TEXT("Pipe indicator scan unavailable because the game ownership field could not be verified."));
            return Suspects;
        }

        Suspects.PipeIndicators = FindSuspectPipeIndicators(World, *OwnerProperty);
        for (const TWeakObjectPtr<AFGBuildablePipelineFlowIndicator>& Suspect : Suspects.PipeIndicators)
        {
            if (const AFGBuildablePipelineFlowIndicator* Indicator = Suspect.Get())
            {
                Report(Sender, FString::Printf(TEXT("Suspect pipe indicator: %s"), *DescribeActor(*Indicator)));
            }
        }
        Report(Sender, FString::Printf(TEXT("Pipe scan found %d suspect indicator(s)."), Suspects.PipeIndicators.Num()));
        return Suspects;
    }

    bool CleanUpCabins(UWorld* World, const TArray<TWeakObjectPtr<AFGElevatorCabin>>& Suspects,
        const AFGPlayerController* Controller, UCommandSender* Sender)
    {
        if (!Sender && Suspects.IsEmpty())
        {
            return true;
        }

        const TWeakObjectPtr<AFGCharacterPlayer> Player = IsValid(Controller)
            ? Cast<AFGCharacterPlayer>(Controller->GetPawn()) : nullptr;
        TOptional<FPlayerRecovery> Recovery;
        int32 Removed = 0;
        int32 Skipped = 0;
        int32 Failed = 0;
        for (const TWeakObjectPtr<AFGElevatorCabin>& Suspect : Suspects)
        {
            AFGElevatorCabin* Cabin = Suspect.Get();
            // Destroy callbacks can change links, so recheck both directions for every candidate.
            if (!IsWorldReady(World) || !IsVanillaCabinWithoutOwner(Cabin) || HasShaftReference(World, Cabin))
            {
                ++Skipped;
                continue;
            }

            const FString Description = DescribeActor(*Cabin);
            TOptional<FPlayerRecovery> CandidateRecovery;
            if (const AFGCharacterPlayer* Character = Player.Get();
                !Recovery.IsSet() && Character && Character->GetWorld() == World)
            {
                const FBox CabinBounds = Cabin->GetComponentsBoundingBox();
                if (CabinBounds.IsValid && IsPlayerInCabinArea(*Character, *Cabin, CabinBounds))
                {
                    CandidateRecovery.Emplace(FPlayerRecovery{
                        GetExitBounds(World, *Cabin, CabinBounds), Cabin->GetActorLocation().Z
                    });
                }
            }

            if (!Cabin->Destroy())
            {
                ++Failed;
                Report(Sender, FString::Printf(TEXT("Could not remove cabin: %s"), *Description));
                continue;
            }

            ++Removed;
            if (CandidateRecovery.IsSet())
            {
                Recovery = CandidateRecovery;
            }
            Report(Sender, FString::Printf(TEXT("Removed orphaned cabin: %s"), *Description));
        }

        if (AFGCharacterPlayer* Character = Player.Get(); Character && IsWorldReady(World) && Recovery.IsSet())
        {
            if (TryRecoverPlayer(*Character, Recovery.GetValue()))
            {
                Report(Sender, TEXT("Moved you outside the elevator to clear, walkable ground."));
            }
            else
            {
                Report(Sender, TEXT("The orphan was removed, but no clear landing was found for player recovery."));
            }
        }

        Report(Sender, FString::Printf(TEXT("Elevator cleanup removed %d cabin(s), skipped %d, failed %d."), Removed, Skipped, Failed));
        return Failed == 0;
    }

    bool CleanUpPipeIndicators(UWorld* World, const TArray<TWeakObjectPtr<AFGBuildablePipelineFlowIndicator>>& Suspects,
        const FObjectProperty& OwnerProperty, UCommandSender* Sender)
    {
        if (!Sender && Suspects.IsEmpty())
        {
            return true;
        }

        int32 Removed = 0;
        int32 Skipped = 0;
        int32 Failed = 0;
        for (const TWeakObjectPtr<AFGBuildablePipelineFlowIndicator>& Suspect : Suspects)
        {
            AFGBuildablePipelineFlowIndicator* Indicator = Suspect.Get();
            if (!IsWorldReady(World) || !IsVanillaIndicatorWithoutOwner(Indicator, OwnerProperty)
                || HasPipeReference(World, Indicator))
            {
                ++Skipped;
                continue;
            }

            const FString Description = DescribeActor(*Indicator);
            if (!Indicator->Destroy())
            {
                ++Failed;
                Report(Sender, FString::Printf(TEXT("Could not remove pipe indicator: %s"), *Description));
                continue;
            }

            ++Removed;
            Report(Sender, FString::Printf(TEXT("Removed orphaned pipe indicator: %s"), *Description));
        }
        Report(Sender, FString::Printf(TEXT("Pipe cleanup removed %d indicator(s), skipped %d, failed %d."),
            Removed, Skipped, Failed));
        return Failed == 0;
    }

    bool ScanAndCleanUpGhosts(UWorld* World, const AFGPlayerController* Controller, UCommandSender* Sender)
    {
        const FObjectProperty* OwnerProperty = FindIndicatorOwnerProperty();
        const FGhostCandidates Suspects = ScanGhosts(World, Sender, OwnerProperty);
        const bool bCabinsCleaned = CleanUpCabins(World, Suspects.Cabins, Controller, Sender);
        const bool bIndicatorsCleaned = OwnerProperty
            && CleanUpPipeIndicators(World, Suspects.PipeIndicators, *OwnerProperty, Sender);
        return bCabinsCleaned && bIndicatorsCleaned;
    }

    bool CanCleanUp(const UWorld& World, const AFGPlayerController* Controller)
    {
        if (World.GetNetMode() == NM_Standalone)
        {
            return true;
        }

        if (!IsValid(Controller) || Controller->GetWorld() != &World)
        {
            return false;
        }
        if (World.GetNetMode() == NM_DedicatedServer)
        {
            return Controller->GetDSPrivilegeLevel() == EPrivilegeLevel::Administrator;
        }
        return Controller->IsLocalController();
    }
}

AGhostScanCommand::AGhostScanCommand()
{
    CommandName = TEXT("ghost-scan");
    Usage = NSLOCTEXT("GhostFixes", "ScanUsage", "/ghost-scan (list orphaned elevator cabins and pipe indicators)");
}

EExecutionStatus AGhostScanCommand::ExecuteCommand_Implementation(
    UCommandSender* Sender, const TArray<FString>& Arguments, const FString&)
{
    if (!Arguments.IsEmpty())
    {
        PrintCommandUsage(Sender);
        return EExecutionStatus::BAD_ARGUMENTS;
    }

    UWorld* World = GetWorld();
    if (!IsWorldReady(World))
    {
        Sender->SendChatMessage(TEXT("Wait for the host world to finish loading."), FLinearColor::Red);
        return EExecutionStatus::UNCOMPLETED;
    }

    const FObjectProperty* OwnerProperty = FindIndicatorOwnerProperty();
    ScanGhosts(World, Sender, OwnerProperty);
    return OwnerProperty ? EExecutionStatus::COMPLETED : EExecutionStatus::UNCOMPLETED;
}

AGhostCleanupCommand::AGhostCleanupCommand()
{
    CommandName = TEXT("ghost-cleanup");
    Usage = NSLOCTEXT("GhostFixes", "CleanupUsage", "/ghost-cleanup (remove orphaned elevator cabins and pipe indicators)");
}

EExecutionStatus AGhostCleanupCommand::ExecuteCommand_Implementation(
    UCommandSender* Sender, const TArray<FString>& Arguments, const FString&)
{
    if (!Arguments.IsEmpty())
    {
        PrintCommandUsage(Sender);
        return EExecutionStatus::BAD_ARGUMENTS;
    }

    UWorld* World = GetWorld();
    if (!IsWorldReady(World))
    {
        Sender->SendChatMessage(TEXT("Wait for the host world to finish loading."), FLinearColor::Red);
        return EExecutionStatus::UNCOMPLETED;
    }

    const AFGPlayerController* Controller = Sender->GetPlayer();
    if (!CanCleanUp(*World, Controller))
    {
        Sender->SendChatMessage(TEXT("Only the multiplayer host or dedicated-server administrator can run cleanup."), FLinearColor::Red);
        return EExecutionStatus::INSUFFICIENT_PERMISSIONS;
    }

    return ScanAndCleanUpGhosts(World, Controller, Sender)
        ? EExecutionStatus::COMPLETED : EExecutionStatus::UNCOMPLETED;
}

UGhostFixesWorldModule::UGhostFixesWorldModule()
{
    bRootModule = true;
    mChatCommands.Add(AGhostScanCommand::StaticClass());
    mChatCommands.Add(AGhostCleanupCommand::StaticClass());
}

void UGhostFixesWorldModule::DispatchLifecycleEvent(ELifecyclePhase Phase)
{
    Super::DispatchLifecycleEvent(Phase);
    UWorld* const World = GetWorld();
    if (Phase != ELifecyclePhase::POST_INITIALIZATION || !World || World->GetNetMode() == NM_Client)
    {
        return;
    }

    // SML dispatches this phase during BeginPlay. Run after the startup call returns.
    constexpr double LocalPlayerReadyTimeout = 15.0;
    const double HostReadyDeadline = FPlatformTime::Seconds() + LocalPlayerReadyTimeout;
    World->GetTimerManager().SetTimerForNextTick(
        FTimerDelegate::CreateUObject(this, &UGhostFixesWorldModule::CleanUpLoadedSave, HostReadyDeadline));
}

void UGhostFixesWorldModule::CleanUpLoadedSave(double HostReadyDeadline)
{
    UWorld* World = GetWorld();
    if (!IsWorldReady(World))
    {
        return;
    }

    const UGameInstance* GameInstance = World->GetGameInstance();
    if (!GameInstance || GameInstance->GetWorld() != World)
    {
        return;
    }

    const UFGSaveSession* SaveSession = World->GetAuthGameMode<AFGGameMode>()->GetSaveSession();
    if (!IsValid(SaveSession) || SaveSession->GetLoadedSaveHeader().SaveName.IsEmpty())
    {
        return;
    }

    const bool bWaitForLocalHost = World->GetNetMode() != NM_DedicatedServer;
    const AFGPlayerController* Host = bWaitForLocalHost
        ? Cast<AFGPlayerController>(GameInstance->GetFirstLocalPlayerController(World)) : nullptr;
    // The game finishes the joining/respawn flow after the player's level streaming completes.
    const bool bHostNotReady = bWaitForLocalHost
        && (!IsValid(Host) || !IsValid(Host->GetPawn()) || Host->IsRespawning());
    if (bHostNotReady && FPlatformTime::Seconds() < HostReadyDeadline)
    {
        constexpr float RetryDelay = 0.25f;
        FTimerHandle Retry;
        World->GetTimerManager().SetTimer(Retry, FTimerDelegate::CreateUObject(
            this, &UGhostFixesWorldModule::CleanUpLoadedSave, HostReadyDeadline), RetryDelay, false);
        return;
    }
    if (bHostNotReady)
    {
        UE_LOG(LogGhostFixes, Display, TEXT("Local player was not ready for elevator recovery. Continuing cleanup."));
    }

    UE_LOG(LogGhostFixes, Display, TEXT("Checking for orphaned elevator cabins and pipe indicators after loading a save."));
    ScanAndCleanUpGhosts(World, bHostNotReady ? nullptr : Host, nullptr);
}
