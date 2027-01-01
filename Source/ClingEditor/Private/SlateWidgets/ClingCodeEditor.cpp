// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "ClingCodeEditor.h"
#include "Asset/ClingCompletionPopup.h"
#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingScriptIncludes.h"
#include "Asset/ClingSlateSymbols.h"
#include "Asset/ClingTypedScriptSource.h"
#include "ClingSourceAccess.h"
#include "ClingSetting.h"
#include "ClingFileScriptWorkspace.h"
#include "Dom/JsonObject.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Serialization/JsonSerializer.h"
#include "CppHighLight/CppRichTextSyntaxHighlightMarshaller.h"
#include "Features/IModularFeatures.h"
#include "HAL/FileManager.h"
#include "InputCoreTypes.h"
#include "Misc/CommandLine.h"
#include "Misc/Paths.h"
#include "SlateWidgets/CppMultiLineEditableTextBox.h"

namespace
{
	bool WriteIfChanged(const FString& Path, const FString& Value)
	{
		FString Previous;
		if (FFileHelper::LoadFileToString(Previous, *Path) && Previous.Equals(Value, ESearchCase::CaseSensitive)) return true;
		const FString Temp = FPaths::CreateTempFilename(*FPaths::GetPath(Path), TEXT("UECling"), TEXT(".tmp"));
		if (FFileHelper::SaveStringToFile(Value, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) &&
			IFileManager::Get().Move(*Path, *Temp, true, false)) return true;
		IFileManager::Get().Delete(*Temp, false);
		return false;
	}

}

namespace ClingCodeWorkspace
{
	// Keep each virtual document near a command with the same include paths
	// as its interpreter. FileScripts can have a much smaller module set.
	bool Prepare(const FString& Workspace, bool bConsole)
	{
		check(IsInGameThread());
		static TSet<FString> Prepared;
		auto& Files = IFileManager::Get();
		if (!Files.DirectoryExists(*Workspace) && !Files.MakeDirectory(*Workspace, true)) return false;
		const FString Database = Workspace / TEXT("compile_commands.json");
		const FString Environment = Workspace / TEXT("UEClingEnvironment.h");
		const FString ScriptRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / ClingFileScripts::SourceDirectory());
		const FString Source = Workspace / (bConsole ? TEXT("UEClingConsoleIndex.cpp") : TEXT("UEClingFragment.cpp"));
		if (bConsole)
		{
			// Index saved project headers separately. They must not be visible in
			// the console document until the user accepts the corresponding edit.
			FString Index = TEXT("// UECling script header index\n");
			for (FString Path : ClingTypedScriptAssets::FindScriptSourceFiles(ScriptRoot))
			{
				if ((!Path.EndsWith(TEXT(".h")) && !Path.EndsWith(TEXT(".hpp"))) ||
					!FPaths::MakePathRelativeTo(Path, *(ScriptRoot + TEXT("/"))) ||
					Path.Contains(TEXT("\"")) || Path.Contains(TEXT("\n")) || Path.Contains(TEXT("\r"))) continue;
				Index += TEXT("#include \"") + Path + TEXT("\"\n");
			}
			if (!WriteIfChanged(Source, Index)) return false;
		}
		if (Prepared.Contains(Workspace) && Files.FileExists(*Database) && Files.FileExists(*Environment)) return true;
		const FString Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"))->GetBaseDir();
		if (!Files.FileExists(*(Plugin / TEXT("ModuleBuildInfos.json"))) ||
			!Files.FileExists(*(Plugin / TEXT("GeneratedHeaderPaths.txt"))) ||
			!Files.FileExists(*UClingSetting::GetGlobalBuildDefinsPath())) return false;

		// Reuse the native compiler's module exports and header search order.
		// A separate snapshot avoids changing a running compiler's settings.
		UClingSetting* Settings = NewObject<UClingSetting>();
		Settings->RefreshIncludePaths();
		if (Settings->ModuleBuildInfos.IsEmpty()) return false;
		TArray<FString> Args{TEXT("clang++"), TEXT("--no-default-config")};
#if PLATFORM_WINDOWS && PLATFORM_CPU_X86_FAMILY
		Args.Add(TEXT("--target=x86_64-pc-windows-msvc"));
#endif
		Settings->AppendCompileArgs(Args);
		Args.Append({TEXT("-I"), ScriptRoot});
		// Search the SDK before the thousands of exported UE paths. Preserve
		// their relative order. This is strictly an analysis command.
		TSet<FString> Seen;
		Settings->IterThroughIncludePaths([&](const FString& Root)
		{
			if (Seen.Contains(Root)) return;
			Seen.Add(Root);
			Args.Append({TEXT("-idirafter"), Root});
		});
		Args.Append({TEXT("-include"), Environment, TEXT("-x"), TEXT("c++"), TEXT("-c"), Source});
		auto Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("directory"), FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()));
		Entry->SetStringField(TEXT("file"), Source);
		TArray<TSharedPtr<FJsonValue>> Arguments;
		Arguments.Reserve(Args.Num());
		for (const FString& Arg : Args) Arguments.Add(MakeShared<FJsonValueString>(Arg));
		Entry->SetArrayField(TEXT("arguments"), MoveTemp(Arguments));
		TArray<TSharedPtr<FJsonValue>> Entries{MakeShared<FJsonValueObject>(Entry)};
		FString Json;
		if (FJsonSerializer::Serialize(Entries, TJsonWriterFactory<>::Create(&Json)) &&
			WriteIfChanged(Environment, Settings->GetEditorCommonHeader()) && WriteIfChanged(Database, Json))
		{
			Prepared.Add(Workspace);
			return true;
		}
		return false;
	}
}

namespace
{
	template<class T>
	T* FindCodeProvider()
	{
		const auto Providers = IModularFeatures::Get().GetModularFeatureImplementations<T>(T::FeatureName());
		return Providers.Num() == 1 ? Providers[0] : nullptr;
	}

	// The built-in view has no language client. Its host handles suggestion
	// acceptance first. Only plain editing keys that reach the text widget
	// should change whitespace.
	bool BasicIndent(const TSharedRef<SMultiLineEditableText>& Input, const FKeyEvent& Event)
	{
		const bool bEnter = Event.GetKey() == EKeys::Enter;
		if ((!bEnter && Event.GetKey() != EKeys::Tab) || Event.IsControlDown() || Event.IsAltDown() ||
			Event.IsCommandDown() || Input->IsTextReadOnly() || (bEnter && Event.IsShiftDown())) return false;
		const auto Info = Input->GetMetaData<FCppCompletionLayoutV1>();
		const auto Layout = Info ? Info->Layout.Pin() : nullptr;
		if (!Layout) return false;
		const auto& Lines = Layout->GetLineModels();
		const auto Selection = Input->GetSelection();
		const auto Start = Selection.GetBeginning(), End = Selection.GetEnd();
		const int32 First = Start.GetLineIndex();
		const int32 Last = End.GetLineIndex() - (End.GetLineIndex() > First && End.GetOffset() == 0 ? 1 : 0);
		if (!Lines.IsValidIndex(First) || !Lines.IsValidIndex(Last)) return false;
		const FString Before = Lines[First].Text->Left(Start.GetOffset());
		if (bEnter)
		{
			if (Start != End) return false;
			const FString Base = Before.Left(Before.Len() - Before.TrimStart().Len());
			const FString Code = Before.TrimEnd();
			const TCHAR Open = Code.IsEmpty() ? 0 : Code[Code.Len()-1];
			TCHAR Close = Open == '{' ? '}' : Open == '[' ? ']' : Open == '(' ? ')' : 0;
			if (Close)
			{
				FString Prefix;
				for (int32 I = 0; I < First; ++I) Prefix += *Lines[I].Text + TEXT("\n");
				TArray<FString> Tokens;
				if (!ClingTypedScriptAssets::TokensBeforeCaret(Prefix + Before, Tokens)) Close = 0;
			}
			FString Next = Base;
			if (Close) Next += Base.EndsWith(TEXT("\t")) ? TEXT("\t") : TEXT("    ");
			if (Next.IsEmpty()) return false;
			const FString Tail = Lines[First].Text->Mid(Start.GetOffset());
			const FString Right = Tail.TrimStart();
			const bool bSplit = Close && !Right.IsEmpty() && Right[0] == Close;
			if (bSplit && Tail.Len() != Right.Len())
				Input->SelectText(Start, FTextLocation(Start, Tail.Len() - Right.Len()));
			Input->InsertTextAtCursor(TEXT("\n") + Next + (bSplit ? TEXT("\n") + Base : FString()));
			Input->GoTo(FTextLocation(First+1, Next.Len()));
			return true;
		}
		if (Start == End && !Event.IsShiftDown())
		{
			int32 Column = 0;
			for (const TCHAR C : Before) Column += C == '\t' ? 4 - Column % 4 : 1;
			Input->InsertTextAtCursor(Lines[First].Text->StartsWith(TEXT("\t")) && Before.TrimStart().IsEmpty()
				? FString(TEXT("\t")) : FString::ChrN(4 - Column % 4, ' '));
			return true;
		}
		auto Adjusted = Selection;
		const SMultiLineEditableText::FScopedEditableTextTransaction Transaction(Input);
		for (int32 Row = First; Row <= Last; ++Row)
		{
			const FString& Line = *Lines[Row].Text;
			const bool bTab = Line.StartsWith(TEXT("\t"));
			int32 Delta = bTab ? 1 : 4;
			if (Event.IsShiftDown())
			{
				int32 Spaces = 0;
				while (Spaces < 4 && Spaces < Line.Len() && Line[Spaces] == ' ') ++Spaces;
				Delta = bTab ? -1 : -Spaces;
				if (!Delta) continue;
				Layout->RemoveAt(FTextLocation(Row, 0), -Delta);
			}
			else Layout->InsertAt(FTextLocation(Row, 0), FString(bTab ? TEXT("\t") : TEXT("    ")));
			for (auto* Point : {&Adjusted.LocationA, &Adjusted.LocationB})
				if (Point->GetLineIndex() == Row && Point->GetOffset() > 0)
					*Point = FTextLocation(Row, FMath::Max(0, Point->GetOffset() + Delta));
		}
		Layout->UpdateIfNeeded();
		if (Start == End) Input->GoTo(Adjusted.LocationB);
		else Input->SelectText(Adjusted.LocationA, Adjusted.LocationB);
		return true;
	}
}

namespace
{
void InjectSlateVocabulary(IHostedCppEditor& Editor)
{
	using EKind = FCppCompletionEntry::EKind;
	TArray<FCppCompletionEntry> Entries;
	Entries.Reserve(UE_ARRAY_COUNT(ClingSlate::Macros) + UE_ARRAY_COUNT(ClingSlate::Widgets));
	for (const auto& Macro : ClingSlate::Macros)
		Entries.Add({Macro.Name, EKind::Macro, Macro.Parameters, Macro.Header, Macro.TypeArgument});
	for (const auto& Widget : ClingSlate::Widgets)
		Entries.Add({Widget.Name, EKind::Type, {}, Widget.Header});
	if (Editor.SetCompletionVocabulary(Entries)) return;

	// 2026.12.31 providers only understand the original input metadata.
	if (const auto Input = Editor.GetTextWidget())
	{
		auto Legacy = MakeShared<FCppCompletionHintsV1>();
		for (const auto& Entry : Entries)
			Legacy->Entries.Add({Entry.Name, Entry.Parameters, Entry.Header});
		Input->AddMetadata(Legacy);
	}
}
}

void SClingCodeEditor::Construct(const FArguments& Args)
{
	SetCanTick(false);
	const bool bFile = Args._FileHost.IsValid();
	const bool bBasic = FParse::Param(FCommandLine::Get(), TEXT("UEClingBasicEditor"));
	if (!bBasic)
	{
		const FString Workspace = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() /
			(bFile ? TEXT("UECling/FileScripts") : TEXT("UECling/EditorDocuments")));
		if (bFile)
		{
			if (auto* Provider = FindCodeProvider<IHostedCppEditorProvider>())
			{
				Hosted = Provider->CreateEditor(Workspace, FString(), Args._FileHost.ToSharedRef());
			}
		}
		else if (auto* Provider = FindCodeProvider<IHostedCppFragmentProvider>())
		{
			auto Host = MakeShared<FCppEditorHost>();
			FragmentHost = Host;
			Host->OnTextChanged.BindLambda([WeakHost = FragmentHost, Changed = Args._OnTextChanged](const FText& Text)
			{
				// Normally the fragment builds its context on focus. Only override
				// the prefix when the owner changes a hidden include in this edit.
				if (auto Pinned = WeakHost.Pin()) Pinned->HiddenPrefix.Unbind();
				Changed.ExecuteIfBound(Text);
			});
			Host->OnKeyDown = Args._OnKeyDownHandler;
			Host->OnNavigate.BindStatic(&SClingCodeEditor::OpenExternalSource);
			auto Fragment = MakeShared<FCppEditorFragment>();
			Fragment->bCompact = Args._Compact;
			Fragment->BuildContext.BindLambda([Context = Args._BuildContext, Workspace](FString& Before, FString& After)
			{
				ClingCodeWorkspace::Prepare(Workspace, false);
				Context.ExecuteIfBound(Before, After);
			});
			Fragment->OnContextLocation = Args._OnContextLocation;
			Fragment->IsReadOnly.BindLambda([ReadOnly = Args._IsReadOnly] { return ReadOnly.Get(true); });
			Hosted = Provider->CreateFragment(Workspace, FString(), Host, Fragment);

			// Only an LSP URI. Do not create a source file or register it for compilation.
			const FGuid Id = Args._DocumentKey.IsEmpty() ? FGuid::NewGuid() : FGuid::NewDeterministicGuid(Args._DocumentKey);
			DocumentPath = Workspace / (Id.ToString() + TEXT(".cpp"));
			const FString Initial = Args._Text.Get().ToString();
			Hosted->ShowHostBuffer(DocumentPath, Initial, Initial);
			if (Args._Text.IsBound())
			{
				BoundText = Args._Text;
				LastBoundValue = BoundText.Get();
				SetCanTick(true);
			}
		}
	}
	const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("UECppEditor"));
	const FString Version = Plugin ? TEXT("UECppEditor ") + Plugin->GetDescriptor().VersionName : FString(TEXT("UECppEditor"));
	if (Hosted)
	{
		InjectSlateVocabulary(*Hosted);
		ProviderDetail = FText::FromString(Version + (bFile ? TEXT(" · file editor") : TEXT(" · embedded C++ editor")));
		ChildSlot[Hosted->GetWidget()];
		return;
	}

	const FName Feature = bFile ? IHostedCppEditorProvider::FeatureName() : IHostedCppFragmentProvider::FeatureName();
	if (bBasic)
		ProviderDetail = INVTEXT("The -UEClingBasicEditor option forces the basic editor.");
	else if (IModularFeatures::Get().GetModularFeatureImplementationCount(Feature) > 1)
		ProviderDetail = FText::FromString(TEXT("Multiple providers registered for ") + Feature.ToString() + TEXT(". Enable only one and restart UE."));
	else if (!bFile && FindCodeProvider<IHostedCppEditorProvider>())
		ProviderDetail = FText::FromString(Version + TEXT(" provides file editing only. Install a version with UECling fragment support (UECppEditor.Fragment.v1) and restart UE."));
	else if (!Plugin || !Plugin->IsEnabled())
		ProviderDetail = INVTEXT("Install or enable a compatible UECppEditor plugin, then restart UE. Basic editing and compilation are available now.");
	else
		ProviderDetail = FText::FromString(Version + TEXT(" did not register ") + Feature.ToString() + TEXT(". Check the plugin version and restart UE."));

	TSharedPtr<ITextLayoutMarshaller> Marshaller;
	if (Args._CreateBasicMarshaller.IsBound()) Marshaller = Args._CreateBasicMarshaller.Execute();
	if (!Marshaller)
	{
		Marshaller = bFile ? FCppRichTextSyntaxHighlightMarshaller::CreateForSource()
			: FCppRichTextSyntaxHighlightMarshaller::CreateForScriptDocument();
	}
	ChildSlot
	[
		SAssignNew(Basic, SCppMultiLineEditableTextBox)
		.Marshaller(Marshaller)
		.AutoWrapText(false)
		.ClearKeyboardFocusOnCommit(false)
		.OnKeyDownHandler(FOnKeyDown::CreateSPLambda(this,
			[this, Host = bFile ? Args._FileHost->OnKeyDown : Args._OnKeyDownHandler](const FGeometry& Geometry, const FKeyEvent& Key)
			{
				if (Host.IsBound())
				{
					const FReply Reply = Host.Execute(Geometry, Key);
					if (Reply.IsEventHandled()) return Reply;
				}
				return BasicIndent(Basic->GetTextWidget().ToSharedRef(), Key) ? FReply::Handled() : FReply::Unhandled();
			}))
		.OnKeyCharHandler(FOnKeyChar::CreateSPLambda(this, [this](const FGeometry&, const FCharacterEvent& Event)
		{
			const bool bTab = Event.GetCharacter() == '\t' && !Event.IsControlDown() && !Event.IsAltDown();
			return bTab || CppCompletionPopup::AdvanceClosing(*Basic->GetTextWidget(), Event)
				? FReply::Handled() : FReply::Unhandled();
		}))
		.IsReadOnly(Args._IsReadOnly)
		.HintText(Args._HintText)
		.Text(Args._Text)
		.OnTextChanged(bFile ? Args._FileHost->OnTextChanged : Args._OnTextChanged)
	];
}

bool SClingCodeEditor::OpenExternalSource(const FString& Path, int32 Line, int32)
{
	const FString Extension = FPaths::GetExtension(Path).ToLower();
	if ((Extension == TEXT("h") || Extension == TEXT("hpp") || Extension == TEXT("cpp") || Extension == TEXT("inl")) &&
		FPaths::FileExists(Path))
	{
		FClingSourceAccessModule::EnsureFileOpenInIDE(Path, FMath::Max(0, Line) + 1);
		return true;
	}
	return false;
}

bool SClingCodeEditor::HasLanguageCompletion() const
{
	return Hosted && Hosted->IsLanguageServerReady();
}

void SClingCodeEditor::UpdateFragmentPrefix(FString Prefix)
{
	if (auto Host = FragmentHost.Pin())
	{
		// Match the fragment's newline convention for LSP line and column mapping.
		Prefix.ReplaceInline(TEXT("\r\n"), TEXT("\n"));
		Prefix.ReplaceInline(TEXT("\r"), TEXT("\n"));
		if (!Prefix.IsEmpty() && !Prefix.EndsWith(TEXT("\n"))) Prefix.AppendChar('\n');
		Host->HiddenPrefix.BindLambda([Text = MoveTemp(Prefix)] { return Text; });
	}
}

FText SClingCodeEditor::GetProviderLabel() const
{
	if (!Hosted) return INVTEXT("Basic editor");
	return HasLanguageCompletion() ? INVTEXT("UECppEditor + language service") : INVTEXT("UECppEditor");
}

FText SClingCodeEditor::GetProviderDetail() const
{
	if (!Hosted) return ProviderDetail;
	const FText Status = Hosted->GetServerStatus();
	return Status.IsEmpty() ? ProviderDetail : FText::Format(INVTEXT("{0}\n{1}"), ProviderDetail, Status);
}

TSharedPtr<SMultiLineEditableText> SClingCodeEditor::GetTextWidget() const
{
	// Hosted editors can replace their text widget when the document changes.
	return Hosted ? Hosted->GetTextWidget() : Basic->GetTextWidget();
}

void SClingCodeEditor::Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime)
{
	SCompoundWidget::Tick(Geometry, CurrentTime, DeltaTime);
	// A property handle can change through undo or a different details panel.
	// Loading a bound value must not fire a second property edit.
	if (Hosted && BoundText.IsBound())
	{
		const FText Current = BoundText.Get();
		if (LastBoundValue.IdenticalTo(Current)) return;
		LastBoundValue = Current;
		FString Value = Current.ToString();
		if (Value.Contains(TEXT("\r")))
		{
			Value.ReplaceInline(TEXT("\r\n"), TEXT("\n"));
			Value.ReplaceInline(TEXT("\r"), TEXT("\n"));
		}
		if (!Value.Equals(GetText().ToString(), ESearchCase::CaseSensitive))
		{
			Hosted->ShowHostBuffer(DocumentPath, Value, Value);
		}
	}
}
