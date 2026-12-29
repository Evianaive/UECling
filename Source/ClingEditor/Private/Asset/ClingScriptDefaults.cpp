#include "Asset/ClingScriptDefaults.h"
#include "ClingScriptBlueprint.h"
#include "UObject/UnrealType.h"
#include <charconv>

namespace ClingScriptDefaults
{
static bool ParseNumber(FString Token, bool bFloat, double& Out)
{
	Token.TrimStartAndEndInline();
	if (bFloat) Token.RemoveFromEnd(TEXT("f"), ESearchCase::IgnoreCase);
	if (Token.IsEmpty()) return false;
	for (TCHAR C : Token)
		if (!FChar::IsDigit(C) && C != '+' && C != '-' && C != '.' && C != 'e' && C != 'E') return false;
	if (Token.RemoveFromStart(TEXT("+")) && Token.StartsWith(TEXT("-"))) return false;
	const auto Bytes = StringCast<ANSICHAR>(*Token);
	const ANSICHAR* End = Bytes.Get() + Bytes.Length();
	if (bFloat)
	{
		// Round once at the declared precision. A round-trippable decimal
		// for FLT_MAX can be slightly larger than FLT_MAX as a double.
		float Value = 0.f;
		const auto Single = std::from_chars(Bytes.Get(), End, Value);
		if (Single.ec != std::errc{} || Single.ptr != End || !FMath::IsFinite(Value)) return false;
		Out = Value;
		return true;
	}
	const auto Parsed = std::from_chars(Bytes.Get(), End, Out);
	return Parsed.ec == std::errc{} && Parsed.ptr == End && FMath::IsFinite(Out);
}

static bool ParseString(const FString& Literal, FString& Out)
{
	FString Value = Literal;
	if (!Value.RemoveFromStart(TEXT("TEXT(\""), ESearchCase::CaseSensitive) || !Value.RemoveFromEnd(TEXT("\")"))) return false;
	Out.Reset();
	for (int32 I = 0; I < Value.Len(); ++I)
	{
		TCHAR C = Value[I];
		if (C == '"' || C == '\n' || C == '\r') return false;
		if (C == '\\')
		{
			if (++I == Value.Len()) return false;
			switch (Value[I])
			{
			case '\\': C = '\\'; break;
			case '"': C = '"'; break;
			case 'n': C = '\n'; break;
			case 't': C = '\t'; break;
			case 'r': C = '\r'; break;
			default: return false;
			}
		}
		Out.AppendChar(C);
	}
	return true;
}

static FString Escape(const FString& Value)
{
	return TEXT("TEXT(\"") + Value.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\""))
		.Replace(TEXT("\r"), TEXT("\\r")).Replace(TEXT("\n"), TEXT("\\n")).Replace(TEXT("\t"), TEXT("\\t")) + TEXT("\")");
}

static FProperty* LocalProperty(const UClingScriptBlueprint& Asset, FName Name)
{
	FProperty* P = Asset.GeneratedClass ? FindFProperty<FProperty>(Asset.GeneratedClass, Name) : nullptr;
	return P && P->GetOwnerClass() == Asset.GeneratedClass ? P : nullptr;
}

// A local details panel and the CDO use the same checked conversion.
template <typename Visitor>
static bool Visit(FProperty* P, void* CDO, const FString& Type, Visitor&& VisitValue)
{
	if (!CDO || !P || P->ArrayDim != 1) return false;
	if (Type == TEXT("int32") && CastField<FIntProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<int32>(CDO));
	else if (Type == TEXT("int64") && CastField<FInt64Property>(P)) VisitValue(*P->ContainerPtrToValuePtr<int64>(CDO));
	else if (Type == TEXT("uint8") && CastField<FByteProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<uint8>(CDO));
	else if (Type == TEXT("FText") && CastField<FTextProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<FText>(CDO));
	else if (Type == TEXT("float") && CastField<FFloatProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<float>(CDO));
	else if (Type == TEXT("double") && CastField<FDoubleProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<double>(CDO));
	else if (Type == TEXT("FString") && CastField<FStrProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<FString>(CDO));
	else if (Type == TEXT("FName") && CastField<FNameProperty>(P)) VisitValue(*P->ContainerPtrToValuePtr<FName>(CDO));
	else if (auto* Bool = CastField<FBoolProperty>(P); Type == TEXT("bool") && Bool && Bool->IsNativeBool())
		VisitValue(*P->ContainerPtrToValuePtr<bool>(CDO));
	else if (auto* S = CastField<FStructProperty>(P))
	{
		if (Type == TEXT("FVector") && S->Struct == TBaseStructure<FVector>::Get()) VisitValue(*P->ContainerPtrToValuePtr<FVector>(CDO));
		else if (Type == TEXT("FVector2D") && S->Struct == TBaseStructure<FVector2D>::Get()) VisitValue(*P->ContainerPtrToValuePtr<FVector2D>(CDO));
		else if (Type == TEXT("FColor") && S->Struct == TBaseStructure<FColor>::Get()) VisitValue(*P->ContainerPtrToValuePtr<FColor>(CDO));
		else if (Type == TEXT("FRotator") && S->Struct == TBaseStructure<FRotator>::Get()) VisitValue(*P->ContainerPtrToValuePtr<FRotator>(CDO));
		else if (Type == TEXT("FLinearColor") && S->Struct == TBaseStructure<FLinearColor>::Get()) VisitValue(*P->ContainerPtrToValuePtr<FLinearColor>(CDO));
		else return false;
	}
	else return false;
	return true;
}
}

bool FClingScriptDefault::HasLiteral(const FString& Type)
{
	return Type == TEXT("bool") || Type == TEXT("uint8") || Type == TEXT("int32") || Type == TEXT("int64") ||
		Type == TEXT("float") || Type == TEXT("double") || Type == TEXT("FString") || Type == TEXT("FName") ||
		Type == TEXT("FText") || Type == TEXT("FVector") || Type == TEXT("FVector2D") || Type == TEXT("FRotator") ||
		Type == TEXT("FLinearColor") || Type == TEXT("FColor");
}

bool FClingScriptDefault::Parse(const FString& Type, const FString& Literal)
{
	using namespace ClingScriptDefaults;
	FString Token = Literal.TrimStartAndEnd();
	if (Type == TEXT("FName") && Token == TEXT("NAME_None")) { String = FName().ToString(); return true; }
	if (Type == TEXT("FText") && Token == TEXT("FText::GetEmpty()")) { String.Reset(); return true; }
	if ((Type == TEXT("FVector") && Token == TEXT("FVector::ZeroVector")) ||
		(Type == TEXT("FVector2D") && Token == TEXT("FVector2D::ZeroVector")) ||
		(Type == TEXT("FRotator") && Token == TEXT("FRotator::ZeroRotator")) ||
		(Type == TEXT("FLinearColor") && Token == TEXT("FLinearColor::Black")))
	{
		*this = {};
		if (Type == TEXT("FLinearColor")) Number[3] = 1.0;
		return true;
	}
	if (Type == TEXT("bool"))
	{
		Number[0] = Token == TEXT("true");
		return Number[0] || Token == TEXT("false");
	}
	if (Type == TEXT("int64") || Type == TEXT("uint8"))
	{
		if (Type == TEXT("int64")) Token.RemoveFromEnd(TEXT("LL"), ESearchCase::IgnoreCase);
		if (!LexTryParseString(Integer, *Token) || LexToString(Integer) != Token) return false;
		return Type == TEXT("int64") || (Integer >= 0 && Integer <= 255);
	}
	if (Type == TEXT("FText"))
	{
		if (!Token.RemoveFromStart(TEXT("FText::FromString("), ESearchCase::CaseSensitive) || !Token.RemoveFromEnd(TEXT(")"))) return false;
		return ParseString(Token.TrimStartAndEnd(), String);
	}
	if (Type == TEXT("int32"))
	{
		int32 Start = Token.StartsWith(TEXT("-")) || Token.StartsWith(TEXT("+")) ? 1 : 0;
		if (Start == Token.Len() || (Token[Start] == '0' && Token.Len() > Start + 1)) return false;
		for (int32 I = Start; I < Token.Len(); ++I) if (!FChar::IsDigit(Token[I])) return false;
		return ParseNumber(Token, false, Number[0]) && Number[0] >= MIN_int32 && Number[0] <= MAX_int32;
	}
	if (Type == TEXT("double") || Type == TEXT("float")) return ParseNumber(Token, Type == TEXT("float"), Number[0]);
	if (Type == TEXT("FString") && Token.StartsWith(TEXT("TEXT("))) return ParseString(Token, String);
	if (!Token.RemoveFromStart(Type + TEXT("("), ESearchCase::CaseSensitive) || !Token.RemoveFromEnd(TEXT(")"))) return false;
	if (Type == TEXT("FName") || Type == TEXT("FString"))
		return ParseString(Token.TrimStartAndEnd(), String) && (Type != TEXT("FName") || String.Len() < NAME_SIZE);
	const bool bColor = Type == TEXT("FLinearColor") || Type == TEXT("FColor");
	if (!bColor && Type != TEXT("FVector") && Type != TEXT("FVector2D") && Type != TEXT("FRotator")) return false;
	TArray<FString> Parts;
	Token.ParseIntoArray(Parts, TEXT(","), false);
	if (Parts.Num() != (bColor ? 4 : Type == TEXT("FVector2D") ? 2 : 3)) return false;
	for (int32 I = 0; I < Parts.Num(); ++I)
	{
		if (Type == TEXT("FColor"))
		{
			FClingScriptDefault Channel;
			if (!Channel.Parse(TEXT("uint8"), Parts[I])) return false;
			Number[I] = double(Channel.Integer);
		}
		else if (!ParseNumber(Parts[I], bColor, Number[I])) return false;
	}
	return true;
}

FString FClingScriptDefault::Literal(const FString& Type) const
{
	if (Type == TEXT("bool")) return Number[0] ? TEXT("true") : TEXT("false");
	if (Type == TEXT("int64") || Type == TEXT("uint8")) return LexToString(Integer);
	if (Type == TEXT("FText")) return TEXT("FText::FromString(") + ClingScriptDefaults::Escape(String) + TEXT(")");
	if (Type == TEXT("FVector2D")) return FString::Printf(TEXT("FVector2D(%.17g, %.17g)"), Number[0], Number[1]);
	if (Type == TEXT("FColor")) return FString::Printf(TEXT("FColor(%d, %d, %d, %d)"), int32(Number[0]), int32(Number[1]), int32(Number[2]), int32(Number[3]));
	if (Type == TEXT("int32")) return FString::FromInt(static_cast<int32>(Number[0]));
	if (Type == TEXT("FString")) return ClingScriptDefaults::Escape(String);
	if (Type == TEXT("FName")) return TEXT("FName(") + ClingScriptDefaults::Escape(String) + TEXT(")");
	if (Type == TEXT("float")) return FString::Printf(TEXT("%.9g"), Number[0]);
	if (Type == TEXT("double")) return FString::Printf(TEXT("%.17g"), Number[0]);
	if (Type == TEXT("FVector") || Type == TEXT("FRotator"))
		return FString::Printf(TEXT("%s(%.17g, %.17g, %.17g)"), *Type, Number[0], Number[1], Number[2]);
	if (Type == TEXT("FLinearColor"))
		return FString::Printf(TEXT("FLinearColor(%.9g, %.9g, %.9g, %.9g)"), Number[0], Number[1], Number[2], Number[3]);
	return {};
}

bool FClingScriptDefault::Read(const UClingScriptBlueprint& Asset, FName Name, const FString& Type)
{
	return Asset.GeneratedClass && ReadValue(ClingScriptDefaults::LocalProperty(Asset, Name), Asset.GeneratedClass->GetDefaultObject(), Type);
}

bool FClingScriptDefault::ReadValue(FProperty* Property, void* Container, const FString& Type)
{
	return ClingScriptDefaults::Visit(Property, Container, Type, [this]<typename T>(const T& Value)
	{
		if constexpr (std::is_same_v<T, FString>) String = Value;
		else if constexpr (std::is_same_v<T, FName> || std::is_same_v<T, FText>) String = Value.ToString();
		else if constexpr (std::is_same_v<T, int64> || std::is_same_v<T, uint8>) Integer = Value;
		else if constexpr (std::is_same_v<T, FVector2D>) { Number[0] = Value.X; Number[1] = Value.Y; }
		else if constexpr (std::is_same_v<T, FVector>) { Number[0] = Value.X; Number[1] = Value.Y; Number[2] = Value.Z; }
		else if constexpr (std::is_same_v<T, FRotator>) { Number[0] = Value.Pitch; Number[1] = Value.Yaw; Number[2] = Value.Roll; }
		else if constexpr (std::is_same_v<T, FLinearColor> || std::is_same_v<T, FColor>) { Number[0] = Value.R; Number[1] = Value.G; Number[2] = Value.B; Number[3] = Value.A; }
		else Number[0] = Value;
	});
}

bool FClingScriptDefault::Write(UClingScriptBlueprint& Asset, FName Name, const FString& Type) const
{
	return Asset.GeneratedClass && WriteValue(ClingScriptDefaults::LocalProperty(Asset, Name), Asset.GeneratedClass->GetDefaultObject(), Type);
}

bool FClingScriptDefault::WriteValue(FProperty* Property, void* Container, const FString& Type) const
{
	return ClingScriptDefaults::Visit(Property, Container, Type, [this]<typename T>(T& Value)
	{
		if constexpr (std::is_same_v<T, FString>) Value = String;
		else if constexpr (std::is_same_v<T, FName>) Value = FName(*String);
		else if constexpr (std::is_same_v<T, FText>) Value = FText::FromString(String);
		else if constexpr (std::is_same_v<T, int64> || std::is_same_v<T, uint8>) Value = static_cast<T>(Integer);
		else if constexpr (std::is_same_v<T, FVector2D>) Value = T(Number[0], Number[1]);
		else if constexpr (std::is_same_v<T, FColor>) Value = T(uint8(Number[0]), uint8(Number[1]), uint8(Number[2]), uint8(Number[3]));
		else if constexpr (std::is_same_v<T, FVector> || std::is_same_v<T, FRotator>) Value = T(Number[0], Number[1], Number[2]);
		else if constexpr (std::is_same_v<T, FLinearColor>) Value = T(float(Number[0]), float(Number[1]), float(Number[2]), float(Number[3]));
		else Value = static_cast<T>(Number[0]);
	});
}
