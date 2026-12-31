#include "ClingKismet.h"
#include "KismetCompilerModule.h"
#include "ClingScriptBlueprintCompiler.h"
#include "ClingScriptBlueprint.h"

#define LOCTEXT_NAMESPACE "FClingKismetModule"

class FClingScriptBlueprintCompilerFactory : public IBlueprintCompiler
{
public:
	virtual bool CanCompile(const UBlueprint* Blueprint) override
	{
		return Cast<UClingScriptBlueprint>(Blueprint) != nullptr;
	}

	virtual void Compile(UBlueprint* Blueprint, const FKismetCompilerOptions& CompileOptions, FCompilerResultsLog& MessageLog) override
	{
		FClingScriptBlueprintCompiler Compiler(CastChecked<UClingScriptBlueprint>(Blueprint), MessageLog, CompileOptions);
		Compiler.Compile();
	}
};

static FClingScriptBlueprintCompilerFactory ClingScriptBlueprintCompilerFactory;

void FClingKismetModule::StartupModule()
{
	// The compilation manager (including the skeleton pass) looks up the
	// exact Blueprint type here. GetCompilers alone serves the legacy path.
	FKismetCompilerContext::RegisterCompilerForBP(UClingScriptBlueprint::StaticClass(),
		[](UBlueprint* BP, FCompilerResultsLog& Log, const FKismetCompilerOptions& Options)
		{
			return MakeShared<FClingScriptBlueprintCompiler>(CastChecked<UClingScriptBlueprint>(BP), Log, Options);
		});
	IKismetCompilerInterface& KismetCompilerModule = FModuleManager::LoadModuleChecked<IKismetCompilerInterface>(TEXT("KismetCompiler"));
	KismetCompilerModule.GetCompilers().Add(&ClingScriptBlueprintCompilerFactory);
}

void FClingKismetModule::ShutdownModule()
{
	if (auto* Module = FModuleManager::GetModulePtr<IKismetCompilerInterface>(TEXT("KismetCompiler")))
		Module->GetCompilers().Remove(&ClingScriptBlueprintCompilerFactory);
}

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FClingKismetModule, ClingKismet);
