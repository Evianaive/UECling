#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"

#include "ClingRuntime.h"
#include "HAL/PlatformTime.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Parse.h"

namespace
{
double PercentileFromSorted(const TArray<double>& SortedSamplesMs, double Percent)
{
	if (SortedSamplesMs.Num() == 0)
	{
		return 0.0;
	}

	if (SortedSamplesMs.Num() == 1)
	{
		return SortedSamplesMs[0];
	}

	const double Rank = (Percent / 100.0) * static_cast<double>(SortedSamplesMs.Num() - 1);
	const int32 Lower = FMath::FloorToInt(Rank);
	const int32 Upper = FMath::CeilToInt(Rank);
	if (Lower == Upper)
	{
		return SortedSamplesMs[Lower];
	}

	const double Alpha = Rank - static_cast<double>(Lower);
	return FMath::Lerp(SortedSamplesMs[Lower], SortedSamplesMs[Upper], Alpha);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FClingInterpreterStartupPerfTest,
	"UECling.Perf.InterpreterStartup",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingInterpreterStartupPerfTest::RunTest(const FString& Parameters)
{
	int32 Iterations = 5;
	FParse::Value(*Parameters, TEXT("Iterations="), Iterations);
	Iterations = FMath::Clamp(Iterations, 1, 200);

	double WarnMs = 1000.0;
	FParse::Value(*Parameters, TEXT("WarnMs="), WarnMs);
	WarnMs = FMath::Max(1.0, WarnMs);

	FString ProfileNameString = TEXT("Default");
	FParse::Value(*Parameters, TEXT("Profile="), ProfileNameString);
	const FName ProfileName(*ProfileNameString);

	FClingRuntimeModule& Runtime = FClingRuntimeModule::Get();
	TArray<double> SamplesMs;
	SamplesMs.Reserve(Iterations);

	for (int32 Index = 0; Index < Iterations; ++Index)
	{
		const double Begin = FPlatformTime::Seconds();
		CppImpl::CppInterpWrapper Interp = Runtime.StartNewInterp(ProfileName);
		const double ElapsedMs = (FPlatformTime::Seconds() - Begin) * 1000.0;
		SamplesMs.Add(ElapsedMs);

		if (!Interp.IsValid())
		{
			AddError(FString::Printf(TEXT("StartNewInterp failed at iteration %d"), Index + 1));
			return false;
		}
	}

	TArray<double> Sorted = SamplesMs;
	Sorted.Sort();

	double SumMs = 0.0;
	for (const double Sample : SamplesMs)
	{
		SumMs += Sample;
	}

	const double AvgMs = SumMs / static_cast<double>(SamplesMs.Num());
	const double MinMs = Sorted[0];
	const double MaxMs = Sorted.Last();
	const double P50Ms = PercentileFromSorted(Sorted, 50.0);
	const double P95Ms = PercentileFromSorted(Sorted, 95.0);

	AddInfo(FString::Printf(
		TEXT("Profile=%s Iterations=%d avg=%.2fms min=%.2fms p50=%.2fms p95=%.2fms max=%.2fms"),
		*ProfileName.ToString(),
		Iterations,
		AvgMs,
		MinMs,
		P50Ms,
		P95Ms,
		MaxMs));

	if (AvgMs > WarnMs)
	{
		AddWarning(FString::Printf(TEXT("Average startup %.2fms is above WarnMs=%.2fms"), AvgMs, WarnMs));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
