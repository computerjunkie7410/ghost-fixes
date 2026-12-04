#pragma once

#include "Command/ChatCommandInstance.h"
#include "Module/GameWorldModule.h"
#include "GhostFixesCommands.generated.h"

UCLASS()
class AGhostScanCommand final : public AChatCommandInstance
{
    GENERATED_BODY()

public:
    AGhostScanCommand();
    EExecutionStatus ExecuteCommand_Implementation(UCommandSender* Sender, const TArray<FString>& Arguments, const FString& Label) override;
};

UCLASS()
class AGhostCleanupCommand final : public AChatCommandInstance
{
    GENERATED_BODY()

public:
    AGhostCleanupCommand();
    EExecutionStatus ExecuteCommand_Implementation(UCommandSender* Sender, const TArray<FString>& Arguments, const FString& Label) override;
};

UCLASS()
class UGhostFixesWorldModule final : public UGameWorldModule
{
    GENERATED_BODY()

public:
    UGhostFixesWorldModule();
    void DispatchLifecycleEvent(ELifecyclePhase Phase) override;

private:
    void CleanUpLoadedSave(double HostReadyDeadline);
};
