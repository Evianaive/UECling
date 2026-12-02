#include "ClingScriptReflectionRegistration.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptClassRegistrationPlanTest,
    "UECling.ScriptReflection.ClassRegistrationPlan",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptClassRegistrationPlanTest::RunTest(const FString& Parameters)
{
    using namespace ClingScriptReflection;
    using UECling::ScriptCache::FReflectedTypeDescriptor;

    const FReflectedTypeDescriptor Child{
        "ProbeChild", "/Script/UEClingCachedScripts.ProbeBase", 0,
        0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr
    };
    const FReflectedTypeDescriptor Base{
        "ProbeBase", "/Script/CoreUObject.Object", 0,
        0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr
    };
    const FReflectedTypeDescriptor* Types[]{&Child, &Base};
    FClassRegistrationPlan Plan;
    FString Error;
    if (!TestTrue(TEXT("Child-first declarations can be planned"),
        PlanClassRegistration(Types, Plan, Error)))
    {
        AddError(Error);
        return false;
    }
    if (TestEqual(TEXT("Every declaration is linked"), Plan.LinkOrder.Num(), 2))
    {
        TestEqual(TEXT("Base links first"), Plan.LinkOrder[0], 1);
        TestEqual(TEXT("Child links second"), Plan.LinkOrder[1], 0);
        TestEqual(TEXT("Child resolves the local parent"), Plan.Classes[0].ParentIndex, 1);
        TestEqual(TEXT("External base path is preserved"), Plan.Classes[1].ExternalParentPath,
            FString(TEXT("/Script/CoreUObject.Object")));
    }

    FReflectedTypeDescriptor InvalidBase = Base;
    Types[1] = &InvalidBase;
    InvalidBase.Parent = "ProbeChild";
    TestFalse(TEXT("Inheritance cycle is rejected"), PlanClassRegistration(Types, Plan, Error));
    TestTrue(TEXT("Cycle has an actionable error"), Error.Contains(TEXT("script_inheritance_cycle")));
    TestEqual(TEXT("Rejected candidates do not disturb the valid plan"), Plan.LinkOrder.Num(), 2);

    InvalidBase = Base;
    InvalidBase.Name = "probEchild";
    TestFalse(TEXT("Case-insensitive duplicate is rejected"), PlanClassRegistration(Types, Plan, Error));
    InvalidBase = Base;
    InvalidBase.Parent = "UndeclaredParent";
    TestFalse(TEXT("Missing local parent is rejected"), PlanClassRegistration(Types, Plan, Error));
    InvalidBase = Base;
    InvalidBase.FunctionCount = 1;
    TestFalse(TEXT("Missing function table is rejected"), PlanClassRegistration(Types, Plan, Error));

    using namespace UECling::ScriptCache;
    const FReflectedPropertyType ObjectType{EReflectedPropertyKind::Object, "ProbeBase", nullptr, nullptr};
    const FReflectedPropertyType ArrayType{EReflectedPropertyKind::Array, nullptr, &ObjectType, nullptr};
    const FReflectedPropertyDescriptor References[]{{"Targets", &ArrayType, 0, nullptr}};
    FReflectedTypeDescriptor Holder = Base;
    Holder.Name = "ProbeHolder";
    Holder.PropertyCount = 1;
    Holder.Properties = References;
    FReflectedTypeDescriptor Independent = Base;
    Independent.Name = "Independent";
    const FReflectedTypeDescriptor* DependencyTypes[]{&Child, &Holder, &Independent, &Base};
    if (TestTrue(TEXT("Plan type dependencies"), PlanClassRegistration(DependencyTypes, Plan, Error)))
    {
        TSet<FName> Replacement;
        Replacement.Add(FName(TEXT("ProbeBase")));
        ExpandClassReplacementSet(Plan, Replacement);
        TestEqual(TEXT("Only affected classes are replaced"), Replacement.Num(), 3);
        TestTrue(TEXT("Include script subclass"), Replacement.Contains(FName(TEXT("ProbeChild"))));
        TestTrue(TEXT("Include nested reference constraint"), Replacement.Contains(FName(TEXT("ProbeHolder"))));
        TestFalse(TEXT("Preserve unrelated class"), Replacement.Contains(FName(TEXT("Independent"))));
    }
    return true;
}
#endif
