#pragma once

#include "IDetailCustomization.h"
#include "IPropertyTypeCustomization.h"

class FCodeStringCustomization : public IPropertyTypeCustomization
{
public:
	static TSharedRef<IPropertyTypeCustomization> MakeInstance() { return MakeShared<FCodeStringCustomization>(); }
	virtual void CustomizeChildren(TSharedRef<IPropertyHandle>, IDetailChildrenBuilder&, IPropertyTypeCustomizationUtils&) override {}
	virtual void CustomizeHeader(TSharedRef<IPropertyHandle> Struct, FDetailWidgetRow& Row, IPropertyTypeCustomizationUtils&) override;
};

class FClingSnippetDetails : public IDetailCustomization
{
public:
	static TSharedRef<IDetailCustomization> MakeInstance() { return MakeShared<FClingSnippetDetails>(); }
	virtual void CustomizeDetails(IDetailLayoutBuilder& Layout) override;
};
