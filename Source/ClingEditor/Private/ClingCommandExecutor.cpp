
#include "ClingCommandExecutor.h"
#include "Asset/ClingScriptIncludes.h"
#include "ClingConsoleAssist.h"
#include "ClingConsoleLanguage.h"
#include "ClingEditorSetting.h"
#include "ClingRuntime.h"
#include "Containers/Ticker.h"
#include "Features/IModularFeatures.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/CommandLine.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "Toolkits/GlobalEditorCommonCommands.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/ISlateEditableTextWidget.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingCommandExecutor"

namespace
{
// The Output Log can submit text without accepting a suggestion. Use the same
// expansion for Enter, pasted text and Tab, before the Worker receives a cell.
bool ExpandClingInput(FString& Source)
{
	if (!GetDefault<UClingEditorSetting>()->bConsoleAutoInclude) return false;
	const auto Edit = ClingTypedScriptAssets::FindConsoleIncludes(Source);
	if (!Edit.Count) return false;
	Source.InsertAt(Edit.Offset, Edit.Insert);
	return true;
}
}

// Output Log requests rows synchronously. Return local matches immediately,
// then ask the same focused console to reread rows when a reply arrives.
// Never synthesize key presses, set the text or disturb another editor.
class FClingCommandExecutor::FBridge
{
	const FString Workspace = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/Console"));
	TWeakPtr<SMultiLineEditableText> Target;
	FClingConsoleLanguage Query;
	TUniquePtr<ICppLanguageSession> Session;
	FTSTicker::FDelegateHandle Ticker;
	FDelegateHandle Unregister;
	TWeakPtr<SWindow> HintWindow;
	TSharedPtr<SBorder> Hint;
	double RequestAt = 0;
	double RetryAt = 0;
	double WarmupUntil = 0;
	bool bRefresh = false;
	bool bContextChanged = false;

	void HideHint()
	{
		if (Hint)
		{
			if (const auto Window = HintWindow.Pin()) Window->RemovePopupLayerSlot(Hint.ToSharedRef());
			Hint.Reset();
			HintWindow.Reset();
		}
	}

	static TSharedPtr<SMultiLineEditableText> FocusedConsole()
	{
		if (!FSlateApplication::IsInitialized()) return nullptr;
		const auto Focus = FSlateApplication::Get().GetKeyboardFocusedWidget();
		if (!Focus || Focus->GetType() != TEXT("SMultiLineEditableText")) return nullptr;
		for (auto Parent = Focus->GetParentWidget(); Parent; Parent = Parent->GetParentWidget())
			if (Parent->GetType() == TEXT("SConsoleInputBox")) return StaticCastSharedPtr<SMultiLineEditableText>(Focus);
		return nullptr;
	}

	void OnUnregistered(const FName& Type, IModularFeature*)
	{
		if (Type != ICppLanguageServiceProvider::FeatureName()) return;
		Session.Reset();
		RetryAt = 0;
		Invalidate();
	}

	bool Tick(float)
	{
		if (IsGarbageCollecting() || UE::IsSavingPackage()) return true;
		const double Now = FPlatformTime::Seconds();
		if (Session)
		{
			Session->Tick();
			if (!Session->IsRunning())
			{
				Session.Reset();
				RetryAt = Now + 10;
				Invalidate();
			}
		}
		if (Query.Input().IsEmpty()) return true;
		const auto Text = Target.Pin();
		if (!Text || Text != FocusedConsole() || !Text->GetText().ToString().Equals(Query.Input(), ESearchCase::CaseSensitive)
			|| !Text->GetSelectedText().IsEmpty())
		{
			Clear();
			return true;
		}
		if (bContextChanged)
		{
			// A previous queued cell may finish while the next one is being typed.
			bContextChanged = false;
			static_cast<ISlateEditableTextWidget&>(*Text).OnTextChanged(Text->GetText());
			return true;
		}
		if (RequestAt > 0 && Now >= RequestAt)
		{
			if (!Session)
			{
				const auto Providers = IModularFeatures::Get().GetModularFeatureImplementations<ICppLanguageServiceProvider>(
					ICppLanguageServiceProvider::FeatureName());
				if (Providers.Num() == 1 && Providers[0]->IsAvailable() && ClingCodeWorkspace::Prepare(Workspace, true))
					Session = Providers[0]->CreateSession(Workspace);
				if (!Session)
				{
					RetryAt = Now + 10;
					RequestAt = 0;
					if (!Hint) Clear();
					return true;
				}
				WarmupUntil = Now + 30;
			}
			if (Session->IsReady())
			{
				Query.Request(*Session, Workspace);
				RequestAt = 0;
			}
		}
		if (Session && Query.Poll(*Session))
		{
			const bool bColdMiss = Now < WarmupUntil && Session->Completions().IsEmpty() && Session->Signature().Label.IsEmpty();
			const double Delay = bColdMiss ? Query.NextIndexRetryDelay() : 0;
			if (Delay > 0)
			{
				// The server can accept requests several seconds before its index
				// is ready. Back off while this exact command still has focus.
				RequestAt = Now + Delay;
			}
			else
			{
				RequestAt = 0;
				TGuardValue<bool> Guard(bRefresh, true);
				static_cast<ISlateEditableTextWidget&>(*Text).OnTextChanged(Text->GetText());
			}
		}
		return true;
	}

public:
	FBridge()
	{
		Unregister = IModularFeatures::Get().OnModularFeatureUnregistered().AddRaw(this, &FBridge::OnUnregistered);
		Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FBridge::Tick), 0.03f);
	}

	~FBridge()
	{
		HideHint();
		FTSTicker::GetCoreTicker().RemoveTicker(Ticker);
		IModularFeatures::Get().OnModularFeatureUnregistered().Remove(Unregister);
	}

	void Clear()
	{
		HideHint();
		Target.Reset();
		Query = {};
		RequestAt = 0;
		bContextChanged = false;
	}

	void Invalidate() { bContextChanged = true; }

	void Suggest(const FString& Input, TArray<FConsoleSuggestion>& Out, bool bAutoInclude)
	{
		if (bRefresh && Query.Input().Equals(Input, ESearchCase::CaseSensitive))
		{
			Query.Suggest(Session.Get(), Out, bAutoInclude);
			return;
		}
		Clear();
		if (!Query.Prepare(Input)) return;
		Query.Suggest(nullptr, Out, bAutoInclude);
		const double Now = FPlatformTime::Seconds();
		const auto Text = FocusedConsole();
		if (!Text || !Text->GetText().ToString().Equals(Input, ESearchCase::CaseSensitive)) { Clear(); return; }
		Target = Text;
		if (RetryAt <= Now && !FParse::Param(FCommandLine::Get(), TEXT("UEClingBasicEditor")))
		{
			RequestAt = Now + 0.08;
		}
	}

	void PresentHint(TArray<FConsoleSuggestion>& Rows)
	{
		// The native list renders Help only on hover. A signature-only row
		// would replace the buffer with itself and consume Tab for no reason.
		HideHint();
		if (Rows.Num() != 1 || !Rows[0].Name.Equals(Query.Input(), ESearchCase::CaseSensitive)) return;
		const auto Text = Target.Pin();
		if (!Text) return;
		const auto Window = FSlateApplication::Get().FindWidgetWindow(Text.ToSharedRef());
		if (!Window) return;
		const auto& Signature = Query.Signature();
		if (Signature.Label.IsEmpty()) return;
		HintWindow = Window;
		SAssignNew(Hint, SBorder)
			.Visibility(EVisibility::HitTestInvisible)
			.BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
			.Padding(FMargin(8, 5))
			[
				SNew(STextBlock)
				.Text(FText::FromString(Signature.Label))
				.HighlightText(FText::FromString(Signature.Active))
				.WrapTextAt(620.0f)
			];
		Window->AddPopupLayerSlot()
			.DesktopPosition_Lambda([Weak = Target, Box = TWeakPtr<SBorder>(Hint)]
			{
				const auto Editor = Weak.Pin();
				const auto Panel = Box.Pin();
				if (!Editor || !Panel) return FVector2D::ZeroVector;
				const auto& Geometry = Editor->GetCachedGeometry();
				return FVector2D(Geometry.LocalToAbsolute(FVector2D(0, -Panel->GetDesiredSize().Y - 5)));
			})
			.Scale(Text->GetCachedGeometry().GetAccumulatedLayoutTransform().GetScale())
			.ClampToWindow(true)
			[ Hint.ToSharedRef() ];
		Rows.Reset();
	}
};

FClingCommandExecutor::FClingCommandExecutor() = default;
FClingCommandExecutor::~FClingCommandExecutor() = default;

void FClingCommandExecutor::OnConsoleCommitted(const FString& Source)
{
	ClingConsoleAssist::Commit(Source);
	if (Bridge && Source.IsEmpty()) Bridge.Reset();
	else if (Bridge) Bridge->Invalidate();
}

FName FClingCommandExecutor::StaticName()
{
	static const FName CmdExecName = TEXT("Cling");
	return CmdExecName;
}

FName FClingCommandExecutor::GetName() const
{
	return StaticName();
}

FText FClingCommandExecutor::GetDisplayName() const
{
	return LOCTEXT("ClingCommandExecutorDisplayName", "Cling");
}

FText FClingCommandExecutor::GetDescription() const
{
	return LOCTEXT("ClingCommandExecutorDescription", "Compile C++ in a Worker and run it in this Editor");
}

FText FClingCommandExecutor::GetHintText() const
{
	return GetDefault<UClingEditorSetting>()->bConsoleAutoInclude
		? LOCTEXT("ClingCommandAutoIncludeHint", "C++  |  Tab to complete and include  |  .r to reset")
		: LOCTEXT("ClingCommandHint", "C++  |  Tab to complete  |  .r to reset");
}

#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
void FClingCommandExecutor::GetAutoCompleteSuggestions(const TCHAR* Input, TArray<FString>& Out)
{
#if ENGINE_MINOR_VERSION >= 5
	TArray<FConsoleSuggestion> Suggestions;
	GetSuggestedCompletions(Input, Suggestions);
	for (auto& Item : Suggestions) Out.Add(MoveTemp(Item.Name));
#else
	FString Source(Input);
	if (ExpandClingInput(Source)) Out.Add(MoveTemp(Source));
#endif
}
#endif

void FClingCommandExecutor::GetExecHistory(TArray<FString>& Out)
{
	IConsoleManager::Get().GetConsoleHistory(TEXT("Cling"), Out);
}

bool FClingCommandExecutor::Exec(const TCHAR* Input)
{
	SCOPED_NAMED_EVENT(Cling_EXEC, FColor::Red);
	IConsoleManager::Get().AddConsoleHistoryEntry(TEXT("Cling"), Input);
	FClingRuntimeModule& Runtime = FClingRuntimeModule::Get();
	FString Source(Input);
	if (Bridge) Bridge->Clear();
	if (Source.TrimStartAndEnd().Equals(TEXT(".r")))
	{
		UE_LOG(LogTemp, Log, TEXT("%s"), Input);
		Runtime.RestartConsoleInterpreter();
		return true;
	}
	ExpandClingInput(Source);
	UE_LOG(LogTemp, Log, TEXT("%s"), *Source);
	Runtime.QueueConsoleInput(MoveTemp(Source));
	return true;
}

bool FClingCommandExecutor::AllowHotKeyClose() const
{
	return true;
}

bool FClingCommandExecutor::AllowMultiLine() const
{
	return true;
}

FInputChord FClingCommandExecutor::GetHotKey() const
{
#if WITH_EDITOR
	return FGlobalEditorCommonCommands::Get().OpenConsoleCommandBox->GetActiveChord(EMultipleKeyBindingIndex::Primary).Get();
#else
	return FInputChord();
#endif
}

FInputChord FClingCommandExecutor::GetIterateExecutorHotKey() const
{
#if WITH_EDITOR
	return FGlobalEditorCommonCommands::Get().SelectNextConsoleExecutor->GetActiveChord(EMultipleKeyBindingIndex::Primary).Get();
#else
	return FInputChord();
#endif
}
#if ENGINE_MAJOR_VERSION==5 && ENGINE_MINOR_VERSION>=5
void FClingCommandExecutor::GetSuggestedCompletions(const TCHAR* Input, TArray<FConsoleSuggestion>& Out)
{
	if (!IsInGameThread() || IsGarbageCollecting() || UE::IsSavingPackage()) return;
	FString Source(Input);
	if (!Bridge) Bridge = MakeUnique<FBridge>();
	const int32 First = Out.Num();
	Bridge->Suggest(Source, Out, GetDefault<UClingEditorSetting>()->bConsoleAutoInclude);
	if (Out.Num() == First && ExpandClingInput(Source))
	{
		Out.Emplace(MoveTemp(Source), LOCTEXT("ClingIncludePreview",
			"Tab inserts the headers. Enter runs the expanded command and keeps your input in the history.").ToString());
	}
	Bridge->PresentHint(Out);
}
#endif
#undef LOCTEXT_NAMESPACE
