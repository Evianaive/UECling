# Author a typed C++ script class

The UE 5.9 Win64 prototype compiles the original C++ class and the generated registration in the same script DLL. UE constructs the compiled C++ object. The registered `FProperty` stores the offset of its actual C++ member.

```cpp
#pragma once

#include "UObject/Object.h"
#include "UObject/UObjectGlobals.h"
#include "ScoreCounter.generated.h"

UCLASS(BlueprintType, Blueprintable)
class UScoreCounter : public UObject
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Score")
    int32 Score = 17;

    UFUNCTION(BlueprintCallable, Category = "Score")
    int32 AddToScore(int32 Input) { return Score + Input; }
};
```

Another C++ script in the same DLL can use the ordinary header, template and member syntax once the class is registered.

```cpp
#include "ScoreCounter.h"

int32 ReadScoreWithBonus(UObject* Outer)
{
    UScoreCounter* Counter = NewObject<UScoreCounter>(Outer);
    Counter->Score = 20;
    return Counter->AddToScore(5);
}
```

## Compile a typed script DLL

Run `GenerateTypedReflection.py` with `--worker`, `--arguments`, `--header`, `--module` and `--output`. `--arguments` points to a JSON array of individual Clang driver flags for the target profile. Include the UE header search paths and defines needed by the original header. Use a separate output directory and keep the `.generated.h` include last in the original header.

The generator bootstraps the header's macro slots and runs the script compiler Worker in Clang AST discovery mode. It validates the selected class and annotated members against that AST, then emits the actual `.generated.h` and `.generated.cpp`. Compile the registration source along with each authored implementation and consumer translation unit using the ordinary Worker. Add the generated directory to their include paths and link their objects against the matching UE import libraries.

On load, the generated startup registrars enter the class and package in UE's compiled-in registry. Use a loaded module with UE's normal registration processing, or an explicit host registration probe on the game thread. The DLL must stay loaded for the lifetime of its native classes. This prototype uses a cold load. The V4 dynamic script-cache publisher has its own admission and retirement contract.

The current generator accepts one public, direct `UObject` subclass per generated module, using the generated default constructor. It supports public reflected `int32` fields and non-static, non-virtual `int32` methods with zero or one named `int32` parameter. The supported marks cover `BlueprintType`, `Blueprintable`, `BlueprintCallable`, `BlueprintPure`, `EditAnywhere`, `BlueprintReadOnly`, `BlueprintReadWrite` and field or method `Category`. Declaration discovery reports unsupported reflected inputs with source locations.
