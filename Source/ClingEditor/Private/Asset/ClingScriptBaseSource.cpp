// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#include "Asset/ClingScriptBaseSource.h"
#include "Asset/ClingCppMethodReader.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingScriptBlueprint.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "SourceCodeNavigation.h"
#include "UObject/UnrealType.h"

namespace
{
struct FClingBaseReader : FClingScriptDeclarationReader
{
	using FClingScriptDeclarationReader::FClingScriptDeclarationReader;

	bool SkipTrivia()
	{
		Skip();
		if (!Peek()) return false;
		if (Peek() == '#')
		{
			// No macro expansion here. The Worker checks the actual target.
			while (Peek() && (Peek() != '\n' || Peek(-1) == '\\')) ++At;
			return true;
		}
		if (Peek() == '"' || Peek() == '\'' || (Peek() == 'R' && Peek(1) == '"'))
		{
			if (!Quoted()) At = Source.Len();
			return true;
		}
		return false;
	}

	bool FindBody(const FString& Type, int32& ClassLine)
	{
		while (Peek())
		{
			if (SkipTrivia()) continue;
			if (!Peek()) return false;
			const int32 Start = At;
			if (Identifier() != TEXT("class"))
			{
				if (At == Start) ++At;
				continue;
			}
			FString Name = Identifier();
			if (Name.EndsWith(TEXT("_API"))) Name = Identifier();
			if (!Name.Equals(Type, ESearchCase::CaseSensitive)) continue;
			Accept(TEXT("final"));
			if (!Accept(TEXT(":")) || Peek() == ':') continue;
			while (Peek() && Peek() != '{' && Peek() != ';')
				if (!SkipTrivia() && Peek() && Peek() != '{' && Peek() != ';') ++At;
			if (!Accept(TEXT("{"))) continue;
			ClassLine = Line(Start) - 1;
			return true;
		}
		return false;
	}
};
}

void FClingScriptBaseSource::Read(const UClass& Base)
{
	*this = {};
	Name = FClingScriptDocument::BaseName(&Base);
	if (const auto* Script = UClingScriptBlueprintFactory::InlineParent(&Base))
	{
		bScript = true;
		Path = Script->GetPathName();
		Text = Script->MethodDocument;
		bHasSource = !Text.IsEmpty();
		FClingScriptDocument Doc;
		FString Error;
		if (bHasSource && FClingScriptDocument::Parse(*Script, Text, Doc, Error))
		{
			for (const auto& M : Doc.Members)
				if (M.bCppVirtual && !M.bCppFinal) Methods.Add({M, M.DeclarationLine - 1});
		}
	}
	else if (Base.HasAnyClassFlags(CLASS_Native))
	{
		// UObject's metadata can point to the no-export UHT declaration.
		if (&Base == UObject::StaticClass())
			Path = FPaths::EngineSourceDir() / TEXT("Runtime/CoreUObject/Public/UObject/Object.h");
		else FSourceCodeNavigation::FindClassHeaderPath(&Base, Path);
		if (!Path.IsEmpty())
		{
			Path = FPaths::ConvertRelativePathToFull(Path);
			bHasSource = FFileHelper::LoadFileToString(Text, *Path);
			if (bHasSource)
			{
				const double Start = FPlatformTime::Seconds();
				Text.ReplaceInline(TEXT("\r\n"), TEXT("\n"));
				FindNativeMethods(Base);
				if (FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
					UE_LOG(LogTemp, Display, TEXT("Native virtual scan %s %.2f ms"), *Name, (FPlatformTime::Seconds() - Start)*1000);
			}
		}
	}
	if (bHasSource) return;
	if (Path.IsEmpty()) Path = Base.GetPathName();
	// Some installed engines omit headers. Show only things UE actually knows.
	Text = TEXT("// ") + Base.GetPathName() + TEXT("\n");
	for (TFieldIterator<FProperty> It(&Base, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		Text += It->GetCPPType() + TEXT(" ") + It->GetName() + TEXT(";\n");
	for (TFieldIterator<UFunction> It(&Base, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		Text += TEXT("// UFunction  ") + It->GetName() + TEXT("\n");
}

void FClingScriptBaseSource::FindNativeMethods(const UClass& Base)
{
	// This list is an authoring convenience, never an input to compilation.
	// Only direct class-scope declarations, never strings, inline bodies,
	// nested types, reflected functions, private members or sibling classes.
	FString Ignored;
	FClingBaseReader Reader(Text, Ignored);
	if (!Reader.FindBody(Name, ClassLine)) return;
	bool bVisible = false, bReflected = false, bOverride = false;
	int32 Start = INDEX_NONE, Virtual = INDEX_NONE;
	int32 Counted = 0, Line = 0;
	auto Finish = [&]
	{
		const int32 Begin = Virtual != INDEX_NONE ? Virtual : Start;
		if (!bVisible || bReflected || Begin == INDEX_NONE || (Virtual == INDEX_NONE && !bOverride)) return;
		FString Decl = Text.Mid(Begin, Reader.At - Begin).TrimStartAndEnd();
		FString Why;
		FClingCppMethodReader Probe(Decl, Why);
		if (Probe.Identifier().EndsWith(TEXT("_API"))) Decl = Decl.Mid(Probe.At).TrimStart();
		FClingCppMethodReader Token(Decl, Why);
		Token.Accept(TEXT("virtual"));
		Token.Accept(TEXT("const"));
		if (!Token.Accept(TEXT("class"))) Token.Accept(TEXT("struct"));
		FString Result;
		if (!Token.Type(Result)) return;
		FClingMethodSignature M;
		M.Name = Token.Identifier();
		const FName Key(*M.Name, FNAME_Find);
		if (M.Name.IsEmpty() || FClingCppMethodReader::RequiresNativeLifetime(M.Name) ||
			(!Key.IsNone() && Base.FindFunctionByName(Key))) return;
		M.bCppVirtual = true;
		M.CppSignature = Decl;
		FClingCppMethodReader Signature(Decl, Why);
		if (!Signature.Read(M, {}) || M.bCppFinal) return;
		while (Counted < Begin) Line += Text[Counted++] == '\n';
		Methods.Add({MoveTemp(M), Line});
	};
	while (Reader.Peek())
	{
		if (Reader.SkipTrivia()) continue;
		const TCHAR C = Reader.Peek();
		if (!C || C == '}') break;
		if (C == '{' || C == ';')
		{
			Finish();
			++Reader.At;
			if (C == '{' && (!Reader.ScanUntil('}') || !Reader.Accept(TEXT("}")))) break;
			Start = Virtual = INDEX_NONE;
			bReflected = bOverride = false;
			continue;
		}
		const int32 Pos = Reader.At;
		const FString Word = Reader.Identifier();
		if (Word.IsEmpty()) { ++Reader.At; continue; }
		if ((Word == TEXT("public") || Word == TEXT("protected") || Word == TEXT("private")) && Reader.Accept(TEXT(":")))
		{
			bVisible = Word != TEXT("private");
			Start = Virtual = INDEX_NONE;
			bReflected = bOverride = false;
			continue;
		}
		if (Start == INDEX_NONE) Start = Pos;
		if (Word == TEXT("UFUNCTION")) bReflected = true;
		if (Word == TEXT("virtual")) Virtual = Pos;
		if (Word == TEXT("override")) bOverride = true;
	}
}
