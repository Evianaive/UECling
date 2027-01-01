#include "Asset/ClingPropertyMetadata.h"

#include "Components/Widget.h"
#include "EdGraphSchema_K2.h"
#include "GameFramework/Actor.h"
#include "Math/UnitConversion.h"

#define LOCTEXT_NAMESPACE "ClingPropertyMetadata"

namespace ClingPropertyMetadata
{
TArray<FOption> Describe(const FEdGraphPinType& Pin, uint64 PropertyFlags, const TMap<FName, FString>& Metadata,
	const UClass* Owner)
{
	using K2 = UEdGraphSchema_K2;
	using E = EInput;
	const FName Category = Pin.PinCategory;
	const UObject* SubType = Pin.PinSubCategoryObject.Get();
	const FName Struct = Category == K2::PC_Struct && SubType ? SubType->GetFName() : NAME_None;
	const bool bString = Category == K2::PC_Name || Category == K2::PC_String;
	const bool bSoft = Category == K2::PC_SoftObject || Category == K2::PC_SoftClass;
	const bool bContainer = Pin.ContainerType != EPinContainerType::None;
	const bool bVector = Struct == TEXT("Vector") || Struct == TEXT("Vector2D") || Struct == TEXT("Vector4");
	const bool bObject = Category == K2::PC_Object || Category == K2::PC_SoftObject;
	const bool bClass = Category == K2::PC_Class || Category == K2::PC_SoftClass;

	TArray<FOption> Result;
	FText Section = LOCTEXT("Details", "Details and visibility");
	auto Add = [&](const TCHAR* Name, E Input, const FText& Help, const TCHAR* Initial = TEXT(""))
	{
		Result.Add(FOption{Name, Section, Help, Input, (Input == E::Boolean || Input == E::Enabled) ? TEXT("true") : Initial, {}});
	};
	// A number of editor consumers check HasMetaData, even for the string "false".
	// Offer a removable flag for those, and explicit true/false for GetBoolMetaData.
	Add(TEXT("EditCondition"), E::Text, LOCTEXT("If", "Boolean member or expression, e.g. bEnabled && Count > 0."));
	if (Metadata.Contains(TEXT("EditCondition")))
	{
		Add(TEXT("EditConditionHides"), E::Flag, LOCTEXT("Hides", "Hide this property when its edit condition is false."));
		Add(TEXT("HideEditConditionToggle"), E::Flag, LOCTEXT("HideToggle", "Hide the checkbox beside this conditional property."));
	}
	if (!bContainer && Category == K2::PC_Boolean)
		Add(TEXT("InlineEditConditionToggle"), E::Flag, LOCTEXT("Inline", "Hide this bool's own row and use it as the switch on another field with EditCondition."));
	Add(TEXT("DisplayAfter"), E::Text, LOCTEXT("After", "Property to follow in the same category."));
	Add(TEXT("DisplayPriority"), E::Integer, LOCTEXT("Priority", "Lower numbers appear earlier among peers."), TEXT("1"));
	Add(TEXT("NoResetToDefault"), E::Flag, LOCTEXT("Reset", "Hide the reset-to-default button."));
	Add(TEXT("ForceRebuildProperty"), E::Text, LOCTEXT("Rebuild", "Name of the sibling Details row to rebuild when this property changes."));
	if (bContainer || !Struct.IsNone() || bObject)
		Add(TEXT("MaxPropertyDepth"), E::PositiveInteger, LOCTEXT("Depth", "Limit how far the editor expands nested properties."), TEXT("1"));
	if (Owner && Owner->IsChildOf<UWidget>())
	{
		Section = LOCTEXT("UMG", "UMG designer");
		Add(TEXT("DesignerRebuild"), E::Flag, LOCTEXT("RebuildWidget", "Rebuild the UMG preview when this widget property changes."));
		if (Category == K2::PC_Delegate && !bContainer)
			Add(TEXT("IsBindableEvent"), E::Flag, LOCTEXT("BindableEvent", "Present this single-cast widget delegate as an event binding."));
	}

	if (PropertyFlags & CPF_BlueprintVisible)
	{
		Section = LOCTEXT("Blueprint", "Blueprint access");
		if ((PropertyFlags & CPF_Edit) && !(PropertyFlags & (CPF_BlueprintReadOnly | CPF_DisableEditOnInstance | CPF_EditConst)))
			Add(TEXT("ExposeOnSpawn"), E::Enabled, LOCTEXT("Spawn", "Add a pin on supported spawn or construction nodes. Remove the key to disable it."));
		Add(TEXT("BlueprintPrivate"), E::Enabled, LOCTEXT("Private", "Restrict access to this variable in other Blueprints."));
		Add(TEXT("DeprecatedProperty"), E::Flag, LOCTEXT("Deprecated", "Mark this variable as deprecated for Blueprint users."));
		if (Metadata.Contains(TEXT("DeprecatedProperty")))
			Add(TEXT("DeprecationMessage"), E::Text, LOCTEXT("Message", "Explain how to replace this deprecated property."));
		if (bObject && !bContainer)
			Add(TEXT("ExposeFunctionCategories"), E::Text, LOCTEXT("Categories", "Comma-separated function categories to expose on this object reference."));
	}

	if (bContainer)
	{
		Section = LOCTEXT("Container", "Container");
		if (Pin.IsArray())
		{
			Add(TEXT("EditFixedOrder"), E::Flag, LOCTEXT("Fixed", "Prevent reordering array entries in Details."));
			Add(TEXT("NoElementDuplicate"), E::Flag, LOCTEXT("NoDuplicate", "Hide the Duplicate action for array elements. Equal values are still allowed."));
			if (Category == K2::PC_Struct)
				Add(TEXT("TitleProperty"), E::Text, LOCTEXT("Title", "Member of the element struct to use as its label, or a format such as {Name} ({Count})."));
		}
		if (Pin.IsMap())
		{
			Add(TEXT("ForceInlineRow"), E::Flag, LOCTEXT("InlineRow", "Place the map key and value on the same row where supported."));
			Add(TEXT("ReadOnlyKeys"), E::Flag, LOCTEXT("ReadOnlyKeys", "Prevent editing existing map keys in Details."));
			if (bString)
				Add(TEXT("GetKeyOptions"), E::Text, LOCTEXT("KeyOptions", "Name of a parameterless reflected function returning choices for map keys."));
			const FName Value = Pin.PinValueType.TerminalCategory;
			if (Value == K2::PC_Name || Value == K2::PC_String)
				Add(TEXT("GetValueOptions"), E::Text, LOCTEXT("ValueOptions", "Name of a parameterless reflected function returning choices for map values."));
		}
	}
	if (bString && !Pin.IsMap())
	{
		Section = LOCTEXT("OptionsSection", "Option source");
		Add(TEXT("GetOptions"), E::Text, LOCTEXT("Options", "Name of a parameterless UFunction returning an array of strings or names. The owner must provide the function."));
	}
	if (bSoft || (Pin.IsMap() && (Pin.PinValueType.TerminalCategory == K2::PC_SoftObject || Pin.PinValueType.TerminalCategory == K2::PC_SoftClass)))
	{
		Section = LOCTEXT("AssetManagement", "Asset manager");
		Add(TEXT("AssetBundles"), E::Text, LOCTEXT("Bundles", "Comma-separated bundle names for soft references collected by the Asset Manager."));
		Add(TEXT("Untracked"), E::Flag, LOCTEXT("Untracked", "Do not use this soft reference to pull the asset into a cook. Ensure another rule includes it if needed."));
	}
	// On a map the primary pin describes the key, not the value. Never
	// infer scalar settings such as ClampMin from a container's primary pin.
	if (bContainer) return Result;

	const bool bEnum = Category == K2::PC_Byte && Cast<UEnum>(SubType);
	const bool bInteger = Category == K2::PC_Int || Category == K2::PC_Int64 || (Category == K2::PC_Byte && !bEnum);
	const bool bGrading = Struct == TEXT("Vector4") && Metadata.Contains(TEXT("ColorGradingMode"));
	const bool bMath = (bVector || Struct == TEXT("Rotator")) && !bGrading;
	const bool bMask = bInteger && Metadata.Contains(TEXT("Bitmask"));
	auto AddNumeric = [&](const TCHAR* Name, E Input, const FText& Help, const TCHAR* Initial = TEXT(""))
	{
		Add(Name, Input, Help, Initial);
		if (Category == K2::PC_Byte)
		{
			Result.Last().MinInteger = 0;
			Result.Last().MaxInteger = MAX_uint8;
		}
		else if (Category == K2::PC_Int64)
		{
			Result.Last().MinInteger = MIN_int64;
			Result.Last().MaxInteger = MAX_int64;
		}
	};
	if (bInteger)
	{
		Section = LOCTEXT("Integer", "Integer");
		Add(TEXT("Bitmask"), E::Flag, LOCTEXT("Mask", "Show this integer as a set of flags instead of a numeric box."));
		if (bMask)
			Add(TEXT("BitmaskEnum"), E::Text, LOCTEXT("MaskEnum", "Path of a flags enum, e.g. /Script/MyModule.EMyFlags."));
		else
		{
			AddNumeric(TEXT("Multiple"), E::PositiveInteger, LOCTEXT("Multiple", "Round edited integers to a multiple of this positive step."), TEXT("1"));
			Add(TEXT("ArrayClamp"), E::Text, LOCTEXT("ArrayClamp", "Array member on this object whose valid indices bound the input."));
		}
	}
	if (bEnum || (bMask && Metadata.Contains(TEXT("BitmaskEnum"))))
	{
		Section = LOCTEXT("Enum", "Enumeration");
		if (!Metadata.Contains(TEXT("InvalidEnumValues")))
			Add(TEXT("ValidEnumValues"), E::Text, LOCTEXT("Valid", "Comma-separated enumerators to offer in the picker."));
		if (!Metadata.Contains(TEXT("ValidEnumValues")))
			Add(TEXT("InvalidEnumValues"), E::Text, LOCTEXT("Invalid", "Comma-separated enumerators to omit from the picker."));
		Add(TEXT("EnumValueDisplayNameOverrides"), E::Text, LOCTEXT("EnumLabels", "Display names for this field only, e.g. First=One. Separate pairs with a semicolon."));
	}
	if ((bInteger && !bMask) || Category == K2::PC_Real || bMath)
	{
		Section = LOCTEXT("Numbers", "Range and units");
		const E Range = bInteger ? E::Integer : E::Number;
		AddNumeric(TEXT("ClampMin"), Range, LOCTEXT("ClampMin", "Minimum value accepted by the Details editor."));
		AddNumeric(TEXT("ClampMax"), Range, LOCTEXT("ClampMax", "Maximum value accepted by the Details editor."));
		AddNumeric(TEXT("UIMin"), Range, LOCTEXT("UIMin", "Lower end of the slider. Use ClampMin for a hard limit."));
		AddNumeric(TEXT("UIMax"), Range, LOCTEXT("UIMax", "Upper end of the slider. Use ClampMax for a hard limit."));
		AddNumeric(TEXT("Delta"), bInteger ? E::PositiveInteger : E::Positive, LOCTEXT("Delta", "Step used when dragging the value."), TEXT("1"));
		Add(TEXT("SliderExponent"), E::Positive, LOCTEXT("Exponent", "Slider response curve. 1 gives linear motion."), TEXT("1"));
		Add(TEXT("LinearDeltaSensitivity"), E::PositiveInteger, LOCTEXT("Sensitivity", "Mouse sensitivity for linear dragging. Set a nonzero Delta first."));
		Add(TEXT("NoSpinbox"), E::Boolean, LOCTEXT("Spin", "Disable dragging the numeric value."));
		if (!bMath && !Metadata.Contains(TEXT("ForceUnits")))
			Add(TEXT("Units"), E::Text, LOCTEXT("Units", "Display units, e.g. cm or s. The editor may scale the unit."));
		if (!bMath && !Metadata.Contains(TEXT("Units")))
			Add(TEXT("ForceUnits"), E::Text, LOCTEXT("ForceUnits", "Display a fixed unit without automatic unit scaling."));
		if (!bMath)
			AddNumeric(TEXT("WheelStep"), bInteger ? E::PositiveInteger : E::Positive, LOCTEXT("WheelStep", "Step used when changing this number with the mouse wheel."));
		if (Category == K2::PC_Real)
			Add(TEXT("MaxFractionalDigits"), E::PositiveInteger, LOCTEXT("Digits", "Maximum number of digits to display after the decimal point."), TEXT("3"));
	}
	if (Struct == TEXT("Vector4"))
	{
		Section = LOCTEXT("Grading", "Color grading");
		Add(TEXT("ColorGradingMode"), E::Text, LOCTEXT("Grade", "Choose the grading control used to edit this four-component vector."), TEXT("gain"));
		Result.Last().Choices = { TEXT("saturation"), TEXT("contrast"), TEXT("gamma"), TEXT("gain"), TEXT("offset") };
	}
	if (bMath)
	{
		Section = LOCTEXT("Coordinates", "Coordinates");
		Add(TEXT("CtrlMultiplier"), E::Positive, LOCTEXT("Ctrl", "Scale component drag steps while holding Ctrl."), TEXT("0.1"));
		Add(TEXT("ShiftMultiplier"), E::Positive, LOCTEXT("Shift", "Scale component drag steps while holding Shift."), TEXT("10"));
		Add(TEXT("SupportDynamicSliderMinValue"), E::Boolean, LOCTEXT("DynamicMin", "Allow the slider range to expand at its lower end."));
		Add(TEXT("SupportDynamicSliderMaxValue"), E::Boolean, LOCTEXT("DynamicMax", "Allow the slider range to expand at its upper end."));
		Add(TEXT("AllowPreserveRatio"), E::Flag, LOCTEXT("Ratio", "Offer a lock for editing components proportionally."));
		if (bVector)
			Add(TEXT("ShowNormalize"), E::Flag, LOCTEXT("Normalize", "Show the Normalize button for a floating-point vector."));
	}
	if (Struct == TEXT("Vector") || Struct == TEXT("Transform"))
	{
		Section = LOCTEXT("Viewport", "Viewport");
		Add(TEXT("MakeEditWidget"), E::Flag, LOCTEXT("Widget", "Show a viewport manipulation widget when editing a supported actor."));
	}

	if (bString || Category == K2::PC_Text)
	{
		Section = LOCTEXT("Strings", "Text input");
		Add(TEXT("MaxLength"), E::PositiveInteger, LOCTEXT("Length", "Maximum character count in the editor."));
		Add(TEXT("MultiLine"), E::Boolean, LOCTEXT("Lines", "Use a multiline text box."));
		Add(TEXT("PasswordField"), E::Boolean, LOCTEXT("Password", "Mask input in Details. The stored text remains readable."));
		if (bString)
		{
			Add(TEXT("AllowedCharacters"), E::Text, LOCTEXT("Characters", "Characters and ranges permitted in this field, e.g. a-zA-Z0-9_."));
			Add(TEXT("HintText"), E::Text, LOCTEXT("Hint", "Placeholder shown while the field is empty."));
		}
		else
		{
			Add(TEXT("UniqueIdWhenEditedOnDefault"), E::Flag, LOCTEXT("TextDefault", "Generate a new localization identity when editing a default."));
			Add(TEXT("UniqueIdWhenEditedOnInstance"), E::Flag, LOCTEXT("TextInstance", "Generate a new localization identity when editing an instance."));
		}
	}
	if (Struct == TEXT("Color") || Struct == TEXT("LinearColor"))
	{
		Section = LOCTEXT("Color", "Color picker");
		Add(TEXT("HideAlphaChannel"), E::Flag, LOCTEXT("Alpha", "Hide the alpha control."));
		Add(TEXT("sRGB"), E::Boolean, LOCTEXT("SRGB", "Set the color picker's sRGB mode."));
		Add(TEXT("InlineColorPicker"), E::Flag, LOCTEXT("InlineColor", "Embed the color picker in the property row."));
		if (!Metadata.Contains(TEXT("OnlyUpdateOnInteractionEnd")))
			Add(TEXT("DontUpdateWhileEditing"), E::Flag, LOCTEXT("OnOK", "Wait for confirmation before updating the color."));
		if (!Metadata.Contains(TEXT("DontUpdateWhileEditing")))
			Add(TEXT("OnlyUpdateOnInteractionEnd"), E::Flag, LOCTEXT("OnRelease", "Apply changes when dragging ends."));
	}

	const bool bDirectory = Struct == TEXT("DirectoryPath");
	const bool bFile = Struct == TEXT("FilePath");
	if (bFile || bDirectory)
	{
		Section = LOCTEXT("File", "Paths");
		if (!Metadata.Contains(TEXT("RelativeToGameDir")))
			Add(TEXT("LongPackageName"), E::Flag, LOCTEXT("Package", "Use a long package path such as /Game/Maps."));
		if (bFile)
		{
			Add(TEXT("FilePathFilter"), E::Text, LOCTEXT("Filter", "File extension such as csv, or a file dialog filter like Text files|*.txt."));
			if (!Metadata.Contains(TEXT("LongPackageName")))
				Add(TEXT("RelativeToGameDir"), E::Flag, LOCTEXT("Game", "Store the file path relative to the project directory."));
		}
		else
		{
			Add(TEXT("ContentDir"), E::Flag, LOCTEXT("Content", "Use a content-browser directory picker."));
			if (!Metadata.Contains(TEXT("RelativeToGameContentDir")))
				Add(TEXT("RelativePath"), E::Flag, LOCTEXT("Relative", "Store a relative directory path."));
			if (!Metadata.Contains(TEXT("RelativePath")))
				Add(TEXT("RelativeToGameContentDir"), E::Flag, LOCTEXT("ContentRelative", "Store a directory relative to the project's Content folder."));
		}
	}
	if (Struct == TEXT("DataTableRowHandle"))
	{
		Section = LOCTEXT("DataTable", "Data table");
		Add(TEXT("RowType"), E::Text, LOCTEXT("Row", "Required row struct path, e.g. /Script/MyModule.ItemRow."));
		Add(TEXT("RowPreviewProperty"), E::Text, LOCTEXT("Preview", "Column from the selected row to preview next to the row name."));
	}
	if (Struct == TEXT("GameplayTag") || Struct == TEXT("GameplayTagContainer"))
	{
		Section = LOCTEXT("Tags", "Gameplay tags");
		Add(TEXT("Categories"), E::Text, LOCTEXT("TagFilter", "Comma-separated root tags, e.g. Ability,State."));
	}
	if (Struct == TEXT("InstancedStruct"))
	{
		Section = LOCTEXT("StructPicker", "Struct picker");
		Add(TEXT("BaseStruct"), E::Text, LOCTEXT("BaseStruct", "Limit choices to this struct and its descendants, e.g. /Script/MyModule.Entry."));
		if (Metadata.Contains(TEXT("BaseStruct")) && !Metadata.Contains(TEXT("ExcludeChildStructs")))
			Add(TEXT("ExcludeBaseStruct"), E::Flag, LOCTEXT("ExcludeBase", "Offer derived structs only."));
		if (Metadata.Contains(TEXT("AllowedClasses")) && !Metadata.Contains(TEXT("ExcludeBaseStruct")))
			Add(TEXT("ExcludeChildStructs"), E::Flag, LOCTEXT("ExcludeChildren", "Do not extend the allowed list to derived structs."));
		Add(TEXT("StructTypeConst"), E::Flag, LOCTEXT("FixedStruct", "Prevent changing the stored struct type in Details."));
		Add(TEXT("HideStructType"), E::Flag, LOCTEXT("HideStruct", "Hide the struct type selector."));
		Add(TEXT("EnableCategories"), E::Flag, LOCTEXT("StructCategories", "Group fields inside this instanced struct by their categories."));
		Add(TEXT("AllowedClasses"), E::Text, LOCTEXT("AllowedStructs", "Comma-separated paths of allowed structs."));
		Add(TEXT("DisallowedClasses"), E::Text, LOCTEXT("DisallowedStructs", "Comma-separated paths of excluded structs."));
		Add(TEXT("ShowTreeView"), E::Flag, LOCTEXT("StructTree", "Show the struct hierarchy."));
		Add(TEXT("HideViewOptions"), E::Flag, LOCTEXT("StructViewer", "Hide the struct viewer's options."));
	}
	if (Struct == TEXT("InstancedPropertyBag"))
	{
		Section = LOCTEXT("Bag", "Property bag");
		Add(TEXT("AllowContainers"), E::Boolean, LOCTEXT("Containers", "Allow container types in the bag's type selector."));
		Add(TEXT("DefaultType"), E::Text, LOCTEXT("DefaultType", "Initial type for a new bag property, e.g. Int32."), TEXT("Int32"));
		Add(TEXT("ChildRowFeatures"), E::Text, LOCTEXT("ChildRows", "Editing controls available on the bag's child rows."), TEXT("Default"));
		Result.Last().Choices = { TEXT("Default"), TEXT("ReadOnly"), TEXT("Core"), TEXT("Extended"), TEXT("All") };
	}
	const bool bComponent = Struct == TEXT("ComponentReference") || Struct == TEXT("SoftComponentReference");
	if (bComponent)
	{
		Section = LOCTEXT("Component", "Component picker");
		Add(TEXT("UseComponentPicker"), E::Flag, LOCTEXT("UsePicker", "Select an actor component with the picker on a level instance."));
		if (Metadata.Contains(TEXT("UseComponentPicker")))
			Add(TEXT("AllowAnyActor"), E::Flag, LOCTEXT("AnyActor", "Include components from other eligible actors in the same level."));
	}

	const bool bClassPath = Struct == TEXT("SoftClassPath");
	const bool bObjectPath = Struct == TEXT("SoftObjectPath");
	const UClass* ObjectClass = Cast<UClass>(SubType);
	const bool bActor = ObjectClass && ObjectClass->IsChildOf<AActor>();
	const bool bAsset = bObjectPath || (bObject && !bActor);
	if (Category == K2::PC_Object)
	{
		Section = LOCTEXT("Object", "Object details");
		Add(TEXT("ShowInnerProperties"), E::Flag, LOCTEXT("InnerObject", "Expand the referenced object's properties in Details."));
		if (Metadata.Contains(TEXT("EditInline")))
		{
			if (!Metadata.Contains(TEXT("AllowEditInlineCustomization")))
				Add(TEXT("NoEditInline"), E::Flag, LOCTEXT("DisableInline", "Disable the existing EditInline behavior on this field."));
			if (!Metadata.Contains(TEXT("NoEditInline")))
				Add(TEXT("AllowEditInlineCustomization"), E::Flag, LOCTEXT("InlineObject", "Run the object's custom Details layout when edited inline."));
		}
	}
	if (bClass || bClassPath || bObject || bObjectPath || (bComponent && Metadata.Contains(TEXT("UseComponentPicker"))))
	{
		Section = LOCTEXT("Classes", "Class filters");
		if (bClassPath || bObjectPath)
		{
			Add(TEXT("MetaClass"), E::Text, LOCTEXT("SoftBase", "Select a Script Blueprint base class or enter a UE class path."));
			Add(TEXT("AllowedClasses"), E::Text, LOCTEXT("SoftAllowed", "Select Script Blueprint classes or enter a list such as UBP_Item,/Script/Engine.Texture2D."));
			Add(TEXT("DisallowedClasses"), E::Text, LOCTEXT("SoftDisallowed", "Exclude Script Blueprint classes or UE class paths, separated by commas."));
		}
		else
		{
			Add(TEXT("AllowedClasses"), E::Text, LOCTEXT("Allowed", "Comma-separated allowed class paths, e.g. /Script/Engine.Texture2D."));
			Add(TEXT("DisallowedClasses"), E::Text, LOCTEXT("Disallowed", "Comma-separated class paths to exclude from the picker."));
		}
	}
	if (bClass || bClassPath)
	{
		Add(TEXT("AllowAbstract"), E::Flag, LOCTEXT("Abstract", "Include abstract classes in the picker."));
		Add(TEXT("BlueprintBaseOnly"), E::Flag, LOCTEXT("Base", "Limit choices to classes usable as Blueprint parents."));
		Add(TEXT("MustImplement"), E::Text, LOCTEXT("Interface", "Path of the interface a selected class must implement."));
		Add(TEXT("ShowTreeView"), E::Flag, LOCTEXT("Tree", "Show the class hierarchy instead of a flat list."));
		Add(TEXT("ShowDisplayNames"), E::Flag, LOCTEXT("Names", "Use class display names."));
		Add(TEXT("HideViewOptions"), E::Flag, LOCTEXT("Hide", "Hide the View Options menu in the class viewer."));
		if (bClass)
		{
			Add(TEXT("DisallowCreateNew"), E::Flag, LOCTEXT("NoNew", "Hide the shortcut for creating a new Blueprint class."));
			if (bActor)
				Add(TEXT("OnlyPlaceable"), E::Flag, LOCTEXT("Placeable", "Offer only actors that can be placed in a level."));
		}
	}
	if (bObject && bActor)
		Add(TEXT("MustBeLevelActor"), E::Boolean, LOCTEXT("Level", "Require an actor in a level."));
	if (bAsset)
	{
		Section = LOCTEXT("Assets", "Asset picker");
		Add(TEXT("ExactClass"), E::Flag, LOCTEXT("Exact", "Require an exact class match in the asset picker."));
		Add(TEXT("DisplayThumbnail"), E::Boolean, LOCTEXT("Thumbnail", "Display the asset thumbnail where supported."));
		if (!Metadata.FindRef(TEXT("DisplayThumbnail")).Equals(TEXT("false"), ESearchCase::IgnoreCase))
			Add(TEXT("ThumbnailSize"), E::Text, LOCTEXT("Size", "Thumbnail dimensions in pixels, e.g. X=64 Y=64."), TEXT("X=64 Y=64"));
		Add(TEXT("NoCreate"), E::Flag, LOCTEXT("NoCreate", "Hide the option to create an asset inside the picker."));
		Add(TEXT("RequiredAssetDataTags"), E::Text, LOCTEXT("RequiredTags", "Require Asset Registry tags, e.g. Tag=Value."));
		Add(TEXT("DisallowedAssetDataTags"), E::Text, LOCTEXT("BlockedTags", "Exclude assets with the specified Asset Registry tags."));
		if (bObject)
			Add(TEXT("ObjectMustImplement"), E::Text, LOCTEXT("ObjectInterface", "Required interface path for this object picker."));
	}
	if (bAsset || (bDirectory && (Metadata.Contains(TEXT("ContentDir")) || Metadata.Contains(TEXT("LongPackageName")))))
	{
		Add(TEXT("ForceShowEngineContent"), E::Flag, LOCTEXT("Engine", "Include engine content in this picker."));
		Add(TEXT("ForceShowPluginContent"), E::Flag, LOCTEXT("Plugin", "Include plugin content in this picker."));
	}
	if (!Struct.IsNone() && !bComponent && !bFile && !bDirectory && !bClassPath && !bObjectPath && !bMath && !bGrading &&
		Struct != TEXT("LinearColor") && Struct != TEXT("Color") && Struct != TEXT("InstancedStruct") && Struct != TEXT("InstancedPropertyBag"))
	{
		Section = LOCTEXT("Struct", "Struct");
		Add(TEXT("ShowOnlyInnerProperties"), E::Flag, LOCTEXT("Inner", "Show individual members where the struct uses the standard property layout."));
	}
	return Result;
}

const FOption* Find(const TArray<FOption>& Options, const FString& Key)
{
	return Options.FindByPredicate([&Key](const FOption& Option) { return Option.Key.Equals(Key, ESearchCase::IgnoreCase); });
}

bool Validate(const FOption& Option, const FString& Value, const TMap<FName, FString>& Metadata, FString& Error)
{
	using E = EInput;
	const FString& Key = Option.Key;
	auto Reject = [&](const FText& Reason)
	{
		Error = Key + TEXT(" — ") + Reason.ToString();
		return false;
	};
	if (Option.Input == E::Flag) return true;
	if (Value.TrimStartAndEnd().IsEmpty())
		return Reject(LOCTEXT("Missing", "Provide a value or remove the key."));
	if (Option.Input == E::Enabled || Option.Input == E::Boolean)
	{
		if (Value == TEXT("true") || (Option.Input == E::Boolean && Value == TEXT("false"))) return true;
		return Reject(Option.Input == E::Boolean ? LOCTEXT("Bool", "Use true or false.") :
			LOCTEXT("Enabled", "Use true, or remove this key to disable it."));
	}
	if (Option.Input == E::Text)
	{
		// The property bag also accepts individual feature names beyond the
		// common presets. Only the color-grading widget has a closed set here.
		if (Key == TEXT("ColorGradingMode") && !Option.Choices.ContainsByPredicate([&](const FString& V) { return V.Equals(Value, ESearchCase::CaseSensitive); }))
			return Reject(LOCTEXT("Vocabulary", "Select a supported value from the list."));
		if ((Key == TEXT("Units") || Key == TEXT("ForceUnits")) && !FUnitConversion::UnitFromString(*Value).IsSet())
			return Reject(LOCTEXT("UnknownUnit", "Select a unit recognized by this editor."));
		if (Key == TEXT("ThumbnailSize"))
		{
			FVector2D Size;
			if (!Size.InitFromString(Value) || !FMath::IsFinite(Size.X) || !FMath::IsFinite(Size.Y) ||
				Size.X < 1 || Size.Y < 1 || Size.X > MAX_int32 || Size.Y > MAX_int32)
				return Reject(LOCTEXT("InvalidSize", "Use positive dimensions such as X=64 Y=64."));
		}
		return true;
	}

	// PropertyEditor uses IsNumeric() checks for clamps and Multiple.
	const bool bInteger = Option.Input == E::Integer || Option.Input == E::PositiveInteger;
	const double Number = FCString::Atod(*Value);
	bool bHasDigit = false;
	for (const TCHAR Ch : Value) bHasDigit |= FChar::IsDigit(Ch);
	if (!Value.IsNumeric() || !FMath::IsFinite(Number) || !bHasDigit ||
		(bInteger && Value.Contains(TEXT("."))))
		return Reject(bInteger ? LOCTEXT("IntegerValue", "Enter a whole number.") : LOCTEXT("NumberValue", "Enter a decimal number."));
	if ((Option.Input == E::Positive || Option.Input == E::PositiveInteger) && Number <= 0)
		return Reject(LOCTEXT("Positive", "Enter a value greater than zero."));
	if (bInteger)
	{
		const bool bNegative = Value[0] == TEXT('-');
		const uint64 Magnitude = FCString::Strtoui64(*Value + (bNegative ? 1 : 0), nullptr, 10);
		// Unsigned subtraction also represents the magnitude of MIN_int64.
		const uint64 Limit = bNegative ? uint64(0) - uint64(Option.MinInteger) : uint64(Option.MaxInteger);
		if (Magnitude > Limit)
			return Reject(LOCTEXT("Range", "The number is outside the integer range for this setting."));
	}

	auto Inverted = [&](const TCHAR* MinKey, const TCHAR* MaxKey)
	{
		if (Key != MinKey && Key != MaxKey) return false;
		const FString* Other = Metadata.Find(FName(Key == MinKey ? MaxKey : MinKey));
		if (!Other || !Other->IsNumeric()) return false;
		const FString& Min = Key == MinKey ? Value : *Other;
		const FString& Max = Key == MaxKey ? Value : *Other;
		return bInteger ? FCString::Atoi64(*Min) > FCString::Atoi64(*Max) : FCString::Atod(*Min) > FCString::Atod(*Max);
	};
	if (Inverted(TEXT("ClampMin"), TEXT("ClampMax")) || Inverted(TEXT("UIMin"), TEXT("UIMax")))
		return Reject(LOCTEXT("Inverted", "The minimum cannot exceed the maximum."));
	return true;
}
}

#undef LOCTEXT_NAMESPACE
