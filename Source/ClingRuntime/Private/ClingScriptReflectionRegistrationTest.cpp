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
    return true;
}
#endif
