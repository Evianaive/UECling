// Private part of ClingInterpreterSession.cpp. A group is an optimization
// for independent accepted scripts, never a new public Blueprint identity.
bool FClingInterpreterSession::CompileGroup(TConstArrayView<FClingMethodSource> Sources,
	FClingCompileTrace& Trace, TArray<FClingInterpreterSession>& Sessions, TArray<FString>& Messages, FString& Error)
{
#if !PLATFORM_WINDOWS
	return false;
#else
	check(IsInGameThread());
	if (Sources.Num() < 2 || Sources.Num() > 8 ||
		!FParse::Param(FCommandLine::Get(), TEXT("UEClingBatchScriptDLLs")) ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingExperimentalMemoryLink")) ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptDLLCache"))) return false;
	const auto& Head = Sources[0];
	TSet<FString> Owners;
	for (const auto& Source : Sources)
	{
		// These are all the source-dependent inputs to ScriptRequest. The
		// editor also excludes script parents and peer references.
		if (!Source.bRestoreAccepted || Source.CacheOwner.IsEmpty() || Owners.Contains(Source.CacheOwner) ||
			Source.Classes.Num() != 1 || !Source.NativeIncludes.Equals(Head.NativeIncludes, ESearchCase::CaseSensitive) ||
			Source.Classes[0].NativePath != Head.Classes[0].NativePath ||
			Source.Classes[0].BaseHeader != Head.Classes[0].BaseHeader) return false;
		Owners.Add(Source.CacheOwner);
	}

	Sessions.SetNum(Sources.Num());
	Messages.SetNum(Sources.Num());
	Trace.Step(TEXT("Prepare shared Script Blueprint environment"));
	Sessions[0] = CreateImpl(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error,
		false, TEXT("Script Blueprint"), &Trace, &Head, false);
	if (!Sessions[0].IsValid()) return false;
	auto& First = *static_cast<FExternal*>(Sessions[0].State.Get());
	if (!First.GroupEnvironment || !First.ScriptArtifact) return false;
	TArray<FExternal*> Units;
	TArray<FString> Names;
	FString Group;
	for (int32 I = 0; I < Sources.Num(); ++I)
	{
		if (I)
		{
			auto Peer = MakeShared<FExternal, ESPMode::ThreadSafe>();
			Peer->CompilerLabel = First.CompilerLabel;
			Peer->CompilerDetail = First.CompilerDetail;
			Peer->ScriptArtifact = FClingScriptArtifact::Create(Sources[I], First.GroupEnvironment->Identity,
				First.GroupArguments, First.Worker.GetAllocationLibrary());
			if (!Peer->ScriptArtifact) return false;
			Sessions[I].State = Peer;
		}
		auto& Unit = *static_cast<FExternal*>(Sessions[I].State.Get());
		const auto& Owner = Sources[I].CacheOwner;
		const FString Name = LexToString(FBlake3::HashBuffer(*Owner, Owner.Len() * sizeof(TCHAR))).Left(32);
		if (Names.Contains(Name)) return false;
		Names.Add(Name);
		Unit.ExportPrefix = TEXT("UECSBP_") + Name + TEXT("_");
		Group += Unit.ScriptArtifact->Key;
		Units.Add(&Unit);
	}
	for (auto* Unit : Units) Unit->ScriptArtifact->JoinGroup(Group);

	// No mixed generations. Every receipt must identify the exact same image
	// and all manifests must still match, including the other members' inputs.
	Trace.Step(TEXT("Check shared Script Blueprint DLL"));
	FString Dll;
	auto Verify = [&](const TArray<TSharedPtr<FJsonValue>>& List, const TCHAR* Layer)
	{
		if (List.IsEmpty()) return false;
		auto Query = MakeShared<FJsonObject>();
		if (List.Num() == 1) Query = List[0]->AsObject().ToSharedRef();
		else Query->SetArrayField(TEXT("members"), List);
		const double Begin = FPlatformTime::Seconds();
		const auto Reply = First.Send(TEXT("check_script_inputs"), Query);
		if (!Reply.bSuccess || !Reply.Fields) return false;
		FString Reason;
		int32 Count = 0;
		bool bMatch = false;
		Reply.Fields->TryGetBoolField(TEXT("match"), bMatch);
		Reply.Fields->TryGetStringField(TEXT("reason"), Reason);
		Reply.Fields->TryGetNumberField(TEXT("input_count"), Count);
		UE_LOG(LogTemp, Display, TEXT("UECling SBP group verify count=%d inputs=%d reason=%s check_ms=%.2f layer=%s"),
			List.Num(), Count, *Reason, (FPlatformTime::Seconds() - Begin) * 1000., Layer);
		return bMatch;
	};
	TArray<TSharedPtr<FJsonValue>> Members;
	for (auto* Unit : Units)
	{
		auto Query = MakeShared<FJsonObject>();
		if (!Unit->ScriptArtifact->Read(Query, Dll)) break;
		Members.Add(MakeShared<FJsonValueObject>(Query));
	}
	const bool bReuse = Members.Num() == Units.Num() && Verify(Members, TEXT("dll")) && FClingScriptArtifact::Reserve(Dll);
	TArray<TSharedPtr<FJsonObject>> Records;
	TArray<FGuid> ProofSessions;
	int32 Compiled = 0;
	if (!bReuse)
	{
		// Ask the current toolchain for the plan. The cached data never
		// supplies command-line switches or the destination paths.
		const auto Plan = First.Send(TEXT("script_link_plan"), MakeShared<FJsonObject>());
		TArray<FString> Args;
		if (!Plan.bSuccess || !Plan.Fields || !Plan.Fields->TryGetStringArrayField(TEXT("arguments"), Args))
		{
			Error = TEXT("The Worker does not support independent Script Blueprint object reuse.");
			return false;
		}
		const FString Target = First.OutputDirectory / (First.Id.ToString(EGuidFormats::Digits) + TEXT("-Cell1"));
		Dll = Target + TEXT(".dll");
		const auto LinkInputs = [](const TArray<FString>& Link, const FString& Stem, TArray<FString>& Inputs) -> int32
		{
			int32 Index = INDEX_NONE;
			for (int32 I = 0; I < Link.Num(); ++I)
			{
				const auto& Arg = Link[I];
				if (Arg.EndsWith(TEXT(".obj")))
				{
					if (Index != INDEX_NONE || !FPaths::IsSamePath(Stem + TEXT(".obj"), Arg)) return INDEX_NONE;
					Index = I;
				}
				else if (!Arg.StartsWith(TEXT("/out:")) && !Arg.StartsWith(TEXT("/implib:")) && !Arg.StartsWith(TEXT("/pdb:")))
					Inputs.Add(Arg);
			}
			return Index;
		};
		TArray<FString> Shared;
		const int32 Position = LinkInputs(Args, Target, Shared);
		if (Position == INDEX_NONE) return false;

		Trace.Step(TEXT("Verify scoped Script Blueprint objects"));
		TArray<FString> Objects;
		Objects.SetNum(Units.Num());
		ProofSessions.SetNum(Units.Num());
		Records.SetNum(Units.Num());
		Members.Reset();
		for (int32 I = 0; I < Units.Num(); ++I)
		{
			auto Query = MakeShared<FJsonObject>();
			if (Units[I]->ScriptArtifact->ReadObject(Query, Objects[I], ProofSessions[I]))
			{
				Records[I] = Query;
				Members.Add(MakeShared<FJsonValueObject>(Query));
			}
		}
		// A changed input in one unit must not invalidate verified peers.
		// The fast, all-matching case hashes common PCM files only once.
		if (!Members.IsEmpty() && !Verify(Members, TEXT("obj")))
		{
			for (auto& Record : Records)
				if (Record && (Members.Num() == 1 || !Verify({MakeShared<FJsonValueObject>(Record)}, TEXT("obj"))))
					Record.Reset();
		}

		Trace.Step(TEXT("Compile missing Script Blueprint objects"));
		for (int32 I = 0; I < Units.Num(); ++I)
		{
			if (Records[I]) continue;
			auto& Unit = *Units[I];
			if (I && !Unit.Open(TEXT("Default"), First.GroupArguments, Error, *First.GroupEnvironment,
				TEXT("Script Blueprint"), nullptr)) return false;
			if (First.Worker.GetAllocationLibrary() != Unit.Worker.GetAllocationLibrary()) return false;
			auto Request = MakeShared<FJsonObject>();
			Request->SetStringField(TEXT("script_scope"), Names[I]);
			Request->SetStringField(TEXT("script_key"), Unit.ScriptArtifact->InputKey());
			Request->SetStringField(TEXT("code"), Sources[I].Code);
			auto Reply = Unit.Send(TEXT("process"), Request);
			FString Prefix;
			TArray<FString> Link;
			int32 Generation = 0;
			if (!Reply.bSuccess || !Reply.Fields || !Reply.Fields->TryGetNumberField(TEXT("generation"), Generation) ||
				Generation != 1 || !Reply.Fields->TryGetStringField(TEXT("script_prefix"), Prefix) ||
				!Prefix.Equals(Unit.ExportPrefix, ESearchCase::CaseSensitive) ||
				!Reply.Fields->TryGetStringArrayField(TEXT("arguments"), Link))
			{
				Error = Reply.Error.IsEmpty() ? TEXT("This Worker cannot isolate Script Blueprint definitions.") : Reply.Error;
				return false;
			}
			Messages[I] = MoveTemp(Reply.Error);
			Records[I] = Reply.Fields;
			ProofSessions[I] = Unit.Id;
			const FString Stem = Unit.OutputDirectory / (Unit.Id.ToString(EGuidFormats::Digits) + TEXT("-Cell1"));
			Objects[I] = Stem + TEXT(".obj");
			TArray<FString> Common;
			if (!FPaths::FileExists(Objects[I]) || LinkInputs(Link, Stem, Common) != Position ||
				Shared.Num() != Common.Num()) return false;
			for (int32 J = 0; J < Shared.Num(); ++J)
				if (!Shared[J].Equals(Common[J], ESearchCase::CaseSensitive)) return false;
			++Compiled;
		}
		Args.RemoveAt(Position);
		Args.Insert(Objects, Position);
		auto Job = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Values;
		for (auto& Arg : Args) Values.Add(MakeShared<FJsonValueString>(Arg));
		Job->SetArrayField(TEXT("arguments"), MoveTemp(Values));
		Trace.Step(TEXT("Link shared Script Blueprint DLL"));
		FJsonObject Timing;
		const auto Linked = RunInterpreterCallOnBackground([&] { return First.Worker.Link(Job, Timing); });
		if (!Linked.bSuccess)
		{
			Error = Linked.Error;
			return false;
		}
		// Disposable clones will never compile a next cell. Their import
		// libraries are not interchangeable, so do not commit a Notebook chain.
		if (!FClingScriptArtifact::Reserve(Dll)) return false;
	}

	Trace.Step(bReuse ? TEXT("Reuse shared Script Blueprint DLL") : TEXT("Load shared Script Blueprint DLL"));
	void* Handle = FPlatformProcess::GetDllHandle(*Dll);
	if (!Handle)
	{
		if (bReuse) First.ScriptArtifact->Invalidate();
		Error = TEXT("Could not load the shared Script Blueprint DLL.");
		return false;
	}
	using FInit = void (*)();
	TArray<FInit> Initializers;
	for (int32 I = 0; I < Units.Num(); ++I)
	{
		auto& Unit = *Units[I];
		auto Find = [&](const TCHAR* Name) { return FPlatformProcess::GetDllExport(Handle, *(Unit.ExportPrefix + Name)); };
		auto Initialize = reinterpret_cast<FInit>(Find(TEXT("UEClingNotebookInitialize")));
		if (!Initialize || !Find(TEXT("UEClingNotebookFinalize")) || !Find(TEXT("UEClingConstruct_V1")) ||
			!Find(TEXT("UEClingClassLayout_V1")) || !Find(TEXT("UEClingMethodLayout_V4")) ||
			(!Sources[I].Classes[0].Virtuals.IsEmpty() && !Find(TEXT("UEClingBindVirtuals_V1"))))
		{
			FPlatformProcess::FreeDllHandle(Handle);
			if (bReuse) First.ScriptArtifact->Invalidate();
			Error = TEXT("The shared DLL does not provide all scoped Script Blueprint entries.");
			return false;
		}
		Initializers.Add(Initialize);
	}

	// No retry after crossing this boundary. Each script still undergoes
	// normal frame, layout, class, constructor and virtual binding checks.
	Trace.Step(TEXT("Initialize scoped Script Blueprint entries"));
	for (int32 I = 0; I < Units.Num(); ++I)
	{
		auto& Unit = *Units[I];
		Initializers[I]();
		Unit.LatestArtifact = Handle;
		Unit.Generation = 1;
		Unit.CompilerDetail += TEXT("\nShared Script Blueprint DLL: ") + FPaths::GetCleanFilename(Dll);
		if (!bReuse) Unit.ScriptArtifact->Record(Records[I], Dll, ProofSessions[I]);
	}
	UE_LOG(LogTemp, Display, TEXT("UECling SBP group %s count=%d objects=%d links=%d reused_obj=%d file=%s"),
		bReuse ? TEXT("hit") : TEXT("built"), Units.Num(), Compiled, bReuse ? 0 : 1, Records.Num() - Compiled, *Dll);
	return true;
#endif
}
