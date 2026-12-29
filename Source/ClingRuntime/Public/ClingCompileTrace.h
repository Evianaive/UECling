#pragma once

#include "CoreMinimal.h"

/** One editor build, one append-only stream under Saved. Never used as a cache key
 *  or as permission to install a candidate. Calls within a job must be sequenced. */
class CLINGRUNTIME_API FClingCompileTrace
{
public:
	FClingCompileTrace(const FString& Kind, const FString& Target, const FString& Plan, FString InId = {});
	~FClingCompileTrace();
	FClingCompileTrace(const FClingCompileTrace&) = delete;
	FClingCompileTrace& operator=(const FClingCompileTrace&) = delete;

	const FString& GetId() const { return Id; }
	const FString& GetDirectory() const { return Directory; }
	void Step(const FString& Label);
	// Close the previous Link interval on the same write as its successor.
	void Step(const FString& Label, const TSharedPtr<class FJsonObject>& PreviousLink);
	// The service owns a different time origin. Do not subtract its timestamps from editor time.
	void ServiceStep(const FString& Label, double Ms);
	void ServiceResult(const TSharedRef<class FJsonObject>& Result);
	void Finish(const FString& State = TEXT("complete"));

	static FString Root();
	static FString Session();
	static uint64 Revision();
	static uint64 CatalogRevision();

private:
	void Append(const TSharedRef<class FJsonObject>& Event);
	FString Id, Directory;
	double Start = 0;
	bool bFinished = false;
};
