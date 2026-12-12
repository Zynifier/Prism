// A cooked Control Rig is a generated class, a hierarchy and a compiled RigVM.
// Create a real editor blueprint and use its controllers to restore those asset contents.

#include "Builders/BuilderUtils.h"
#include "Builders/CookedRigGraph.h"
#include "ControlRig.h"
#include "ControlRigBlueprint.h"
#include "ControlRigBlueprintFactory.h"
#include "ControlRigGizmoLibrary.h"
#include "Engine/SkeletalMesh.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/PackageName.h"
#include "RigVMModel/RigVMGraph.h"
#include "Rigs/RigHierarchyController.h"
#include "Rigs/RigHierarchyMetadata.h"

DEFINE_LOG_CATEGORY_STATIC(LogRefractionRig, Log, All);

namespace
{
	using namespace RefractionUtil;

	int64 RigEnum(FRJ Value, const UEnum* Enum, int64 Default = INDEX_NONE)
	{
		int64 Number = Value.AsInt(INDEX_NONE);
		if (Value.IsString())
		{
			FString Name = Value.Str();
			Name.Split(TEXT("::"), nullptr, &Name);
			Number = Enum->GetValueByNameString(Name);
		}
		return Enum->IsValidEnumValue(Number) ? Number : Default;
	}

	FRigElementKey ElementKey(FRJ Json)
	{
		const FRJ Type = Json.Get(TEXT("Type"));
		const int64 Value = Type.AsString() == TEXT("Space") ? static_cast<int64>(ERigElementType::Null)
			: RigEnum(Type, StaticEnum<ERigElementType>(), static_cast<int64>(ERigElementType::None));
		return FRigElementKey(FName(*Json.GetString(TEXT("Name"))), static_cast<ERigElementType>(Value));
	}

	FTransform RigInitialTransform(FRJ Storage)
	{
		const FRJ Transform = Storage.Get(TEXT("Initial")).Get(TEXT("Local")).Get(TEXT("Transform"));
		const FRJ R = Transform.Get(TEXT("Rotation"));
		const FQuat Q(R.GetDouble(TEXT("X")), R.GetDouble(TEXT("Y")), R.GetDouble(TEXT("Z")), R.GetDouble(TEXT("W")));
		return Q.IsNormalized() ? JsonTransform(Transform) : FTransform::Identity;
	}

	FRigElementWeight RigWeight(FRJ Json)
	{
		return Json ? FRigElementWeight(Json.GetDouble(TEXT("Location")), Json.GetDouble(TEXT("Rotation")), Json.GetDouble(TEXT("Scale")))
			: FRigElementWeight(1.f);
	}

	struct FRestoredRigParent
	{
		FRigElementKey Key;
		FRigElementWeight Initial;
		FRigElementWeight Current;
	};

	struct FRestoredRigElement
	{
		FRJ Json;
		FRigElementKey Key;
		FRigElementKey PrimaryParent;
		TArray<FRestoredRigParent> Parents;
	};

	FRestoredRigElement DescribeRigElement(FRJ Json)
	{
		FRestoredRigElement Element{ Json, ElementKey(Json.Get(TEXT("LoadedKey"))), ElementKey(Json.Get(TEXT("ParentKey"))), {} };
		const FRJ Storage = Json.Get(TEXT("ParentConstraints"));
		FRJ Constraints = Storage.Get(TEXT("ParentConstraints"));
		const FRJ Weights = Storage.Get(TEXT("ParentConstraintsData"));
		if (!Constraints) Constraints = Storage.Get(TEXT("ParentConstraints_Deprecated"));
		if (!Constraints) Constraints = Storage; // Some exporters write the constraints as a flat array.
		for (int32 I = 0; Constraints.IsArray() && I < Constraints.Num(); ++I)
		{
			const FRJ Constraint = Constraints[I];
			FRigElementKey Key = ElementKey(Constraint.Get(TEXT("ParentKey")));
			if (!Key.IsValid()) Key = ElementKey(Constraint.Get(TEXT("ParentElement")).Get(TEXT("LoadedKey")));
			if (!Key.IsValid()) Key = ElementKey(Constraint.Get(TEXT("ParentElement")).Get(TEXT("Key")));
			if (!Key.IsValid()) continue;
			const FRJ Data = Weights[I] ? Weights[I] : Constraint;
			Element.Parents.Add({ Key, RigWeight(Data.Get(TEXT("InitialWeight"))), RigWeight(Data.Get(TEXT("Weight"))) });
		}
		if (!Element.PrimaryParent.IsValid() && !Element.Parents.IsEmpty()) Element.PrimaryParent = Element.Parents[0].Key;
		return Element;
	}

	FRigElementKey AddRigElement(FBuildContext& Ctx, URigHierarchyController* Controller, const FRestoredRigElement& Element, const FRigElementKey& Parent)
	{
		const FRJ Json = Element.Json;
		const FName Name = Element.Key.Name;
		const FTransform Pose = RigInitialTransform(Json.Get(TEXT("PoseStorage")));
		switch (Element.Key.Type)
		{
		case ERigElementType::Bone:
			return Controller->AddBone(Name, Parent, Pose, false, static_cast<ERigBoneType>(RigEnum(Json.Get(TEXT("BoneType")), StaticEnum<ERigBoneType>(), 0)));
		case ERigElementType::Null:
			return Controller->AddNull(Name, Parent, Pose, false);
		case ERigElementType::Control:
		{
			FRigControlSettings Settings;
			FRJ SettingsJson = Json.Get(TEXT("Settings"));
			if (!SettingsJson) SettingsJson = Json.Get(TEXT("TopologyControlSettings"));
			const FRJ Shape = Json.Get(TEXT("ControlSettingsShapeData"));
			ApplyStruct(Ctx, FRigControlSettings::StaticStruct(), &Settings, SettingsJson);
			ApplyStruct(Ctx, FRigControlSettings::StaticStruct(), &Settings, Shape);
			for (auto Pair : { TPair<const TCHAR*, FRigControlValue*>{ TEXT("MinimumValue"), &Settings.MinimumValue }, { TEXT("MaximumValue"), &Settings.MaximumValue } })
			{
				const FRJ Limit = SettingsJson.Get(Pair.Key);
				if (Limit.Has(TEXT("Float00"))) ApplyStruct(Ctx, FRigControlValueStorage::StaticStruct(), &Pair.Value->GetRef<FRigControlValueStorage>(), Limit);
			}
			const FString EnumPath = SettingsJson.GetString(TEXT("ControlEnumPath"));
			if (!EnumPath.IsEmpty() && EnumPath != TEXT("None")) Settings.ControlEnum = LoadObject<UEnum>(nullptr, *Ctx.Session.RemapSoftPath(EnumPath));
			FRigControlValue Value;
			Value.SetFromTransform(Pose, Settings.ControlType, Settings.PrimaryAxis);
			return Controller->AddControl(Name, Parent, Settings, Value, RigInitialTransform(Json.Get(TEXT("Offset"))), RigInitialTransform(Json.Get(TEXT("Shape"))), false);
		}
		case ERigElementType::Curve:
			return Controller->AddCurve(Name, Json.GetDouble(TEXT("Value")), false);
		case ERigElementType::RigidBody:
		{
			FRigRigidBodySettings Settings;
			ApplyStruct(Ctx, FRigRigidBodySettings::StaticStruct(), &Settings, Json.Get(TEXT("Settings")));
			return Controller->AddRigidBody(Name, Parent, Settings, Pose);
		}
		case ERigElementType::Reference:
			return Controller->AddReference(Name, Parent, FRigReferenceGetWorldTransformDelegate());
		case ERigElementType::Connector:
		{
			FRigConnectorSettings Settings;
			ApplyStruct(Ctx, FRigConnectorSettings::StaticStruct(), &Settings, Json.Get(TEXT("Settings")));
			return Controller->AddConnector(Name, Settings);
		}
		case ERigElementType::Socket:
		{
			FLinearColor Color = FLinearColor::White;
			ApplyStruct(Ctx, TBaseStructure<FLinearColor>::Get(), &Color, Json.Get(TEXT("Color")));
			return Controller->AddSocket(Name, Parent, Pose, false, Color, Json.GetString(TEXT("Description")));
		}
		default:
			return FRigElementKey();
		}
	}

	struct FRigMetadataAccess : FRigBaseElement
	{
		static FRigBaseMetadata* Create(FRigBaseElement* Element, FName Name, ERigMetadataType Type)
		{
			return (Element->*(&FRigMetadataAccess::SetupValidMetadata))(Name, Type);
		}
	};

	void RestoreRigMetadata(FBuildContext& Ctx, FRJ Entries, URigHierarchy* Hierarchy, const TMap<FRigElementKey, FRigElementKey>& Keys)
	{
		for (int32 I = 0; I < Entries.Num(); ++I)
		{
			const FRJ Entry = Entries[I];
			const FRigElementKey* Key = Keys.Find(ElementKey(Entry.Get(TEXT("Key"))));
			FRigBaseElement* Element = Key ? Hierarchy->Find(*Key) : nullptr;
			if (!Element) continue;
			const FRJ Fields = Entry.Get(TEXT("Value")).Get(TEXT("MetadataMap"));
			for (int32 F = 0; F < Fields.Num(); ++F)
			{
				const FString& Name = Fields.KeyAt(F);
				const FRJ Field = Fields.Get(*Name);
				const FRJ Value = Field.Get(TEXT("Value"));
				const int64 Type = RigEnum(Field.Get(TEXT("Type")), StaticEnum<ERigMetadataType>());
				if (!Value || Type == INDEX_NONE || Type == static_cast<int64>(ERigMetadataType::Invalid)) continue;
				FRigBaseMetadata* Metadata = FRigMetadataAccess::Create(Element, FName(*Name), static_cast<ERigMetadataType>(Type));
				if (!Metadata || !Metadata->GetMetadataStruct()) continue;
				if (FProperty* Prop = Metadata->GetMetadataStruct()->FindPropertyByName(TEXT("Value")))
					RefractionApplyValue(Ctx.Session, &Ctx.Package, Prop, Prop->ContainerPtrToValuePtr<void>(Metadata), Value, Hierarchy);
			}
		}
	}

	void RestoreRigHierarchy(FBuildContext& Ctx, UControlRigBlueprint* BP, FRJ Export)
	{
		const FRJ Elements = Export.Get(TEXT("Elements"));
		if (!Elements.IsArray()) { Ctx.Warn(TEXT("Control Rig hierarchy did not decode")); return; }
		URigHierarchy* Hierarchy = BP->GetHierarchy();
		URigHierarchyController* Controller = BP->GetHierarchyController();
		Hierarchy->Reset();
		TArray<FRestoredRigElement> Descriptions;
		Descriptions.Reserve(Elements.Num());
		for (int32 I = 0; I < Elements.Num(); ++I) Descriptions.Add(DescribeRigElement(Elements[I]));
		TMap<FRigElementKey, FRigElementKey> Keys;
		TBitArray<> Added(false, Descriptions.Num());
		int32 Orphans = 0;
		auto Add = [&](int32 I, const FRigElementKey& Parent)
		{
			Added[I] = true;
			const FRestoredRigElement& Description = Descriptions[I];
			if (!Description.Key.IsValid() || Keys.Contains(Description.Key)) return;
			const FRigElementKey NewKey = AddRigElement(Ctx, Controller, Description, Parent);
			if (!NewKey.IsValid()) return;
			Keys.Add(Description.Key, NewKey);
			if (FRigControlElement* Control = Hierarchy->Find<FRigControlElement>(NewKey))
				ApplyStruct(Ctx, FRigPreferredEulerAngles::StaticStruct(), &Control->PreferredEulerAngles, Description.Json.Get(TEXT("PreferredEulerAngles")));
			if (Description.Key.Type == ERigElementType::Curve && !Description.Json.GetBool(TEXT("bIsValueSet"), true)) Hierarchy->UnsetCurveValue(NewKey);
		};
		for (;;)
		{
			bool bProgress = false;
			for (int32 I = 0; I < Descriptions.Num(); ++I)
			{
				if (Added[I]) continue;
				const FRigElementKey& Parent = Descriptions[I].PrimaryParent;
				if (Parent.IsValid() && !Keys.Contains(Parent)) continue;
				Add(I, Keys.FindRef(Parent));
				bProgress = true;
			}
			if (!bProgress) break;
		}
		for (int32 I = 0; I < Descriptions.Num(); ++I)
		{
			if (Added[I]) continue;
			Add(I, Keys.FindRef(Descriptions[I].PrimaryParent));
			if (!Keys.Contains(Descriptions[I].PrimaryParent)) ++Orphans;
		}
		int32 MissingConstraints = 0;
		for (const FRestoredRigElement& Element : Descriptions)
		{
			const FRigElementKey* Child = Keys.Find(Element.Key);
			if (!Child) continue;
			const FRigElementKey First = Hierarchy->GetFirstParent(*Child);
			for (const FRestoredRigParent& Parent : Element.Parents)
			{
				const FRigElementKey* Key = Keys.Find(Parent.Key);
				if (!Key || (*Key != First && !Controller->AddParent(*Child, *Key, 0.f, false))) { ++MissingConstraints; continue; }
				Hierarchy->SetParentWeight(*Child, *Key, Parent.Initial, true);
				Hierarchy->SetParentWeight(*Child, *Key, Parent.Current, false);
			}
		}
		RestoreRigMetadata(Ctx, Export.Get(TEXT("LoadedElementMetadata")), Hierarchy, Keys);
		UE_LOG(LogRefractionRig, Log, TEXT("%s: restored %d/%d hierarchy elements"), *BP->GetName(), Keys.Num(), Elements.Num());
		if (Keys.Num() != Elements.Num() || Orphans || MissingConstraints)
			Ctx.Warn(FString::Printf(TEXT("Control Rig hierarchy: %d element(s) skipped, %d unparented, %d missing parent constraint(s)"), Elements.Num() - Keys.Num(), Orphans, MissingConstraints));
	}

	FRJ FindRigExport(FBuildContext& Ctx, FRJ Ref, const TCHAR* Type, const FString& Name = FString())
	{
		const FRJ Found = Deref(Ctx, Ref);
		if (Found.Has(TEXT("Type"))) return Found;
		for (const FExportSlot& Slot : Ctx.Package.Slots)
			if ((!Type || Slot.Type == Type) && (Name.IsEmpty() || Slot.SourceName == Name)) return Slot.Json;
		return FRJ();
	}

	struct FRigDefaultFilter : FRefractionBuilder
	{
		virtual bool SkipProperty(const FString& Name) const override
		{
			return Name == TEXT("DynamicHierarchy") || Name == TEXT("VM") || Name == TEXT("ExtendedExecuteContext") || Name == TEXT("DataSourceRegistry");
		}
	};

	class FControlRigBuilder : public FRefractionBuilder
	{
	public:
		virtual bool AcceptSubobject(FBuildContext& Ctx, int32 Child) override { return false; }
		virtual bool HandlesPostEdit() const override { return true; }
		virtual bool SkipProperty(const FString& Name) const override { return true; }

		virtual UObject* Create(FBuildContext& Ctx, UObject* Outer, UClass* Class, FName Name, EObjectFlags Flags) override
		{
			if (Ctx.Package.bIsMap || Outer != Ctx.Package.Package) return nullptr;
			const FString AssetName = FPackageName::GetShortName(Ctx.Package.TargetPath);
			if (UControlRigBlueprint* Existing = FindObject<UControlRigBlueprint>(Outer, *AssetName)) return Existing->GeneratedClass;
			const FRJ Super = Ctx.Json().Get(TEXT("Super"));
			UClass* Parent = Cast<UClass>(Ctx.Session.ResolveReference(Super ? Super : Ctx.Json().Get(TEXT("SuperStruct")), &Ctx.Package));
			if (!Parent || !Parent->IsChildOf(UControlRig::StaticClass()) || !FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent))
			{
				Ctx.Warn(TEXT("Control Rig parent unavailable; using UControlRig"));
				Parent = UControlRig::StaticClass();
			}
			UControlRigBlueprintFactory* Factory = NewObject<UControlRigBlueprintFactory>();
			Factory->ParentClass = Parent;
			UControlRigBlueprint* BP = Cast<UControlRigBlueprint>(Factory->FactoryCreateNew(UControlRigBlueprint::StaticClass(), Outer, FName(*AssetName), Flags, nullptr, GWarn));
			return BP ? BP->GeneratedClass : nullptr;
		}

		virtual bool Build(FBuildContext& Ctx) override
		{
			const UClass* Class = Cast<UClass>(Ctx.Object());
			UControlRigBlueprint* BP = Class ? Cast<UControlRigBlueprint>(Class->ClassGeneratedBy) : nullptr;
			if (!BP) return false;
			const FRJ DefaultExport = FindRigExport(Ctx, Ctx.Json().Get(TEXT("ClassDefaultObject")), nullptr, TEXT("Default__") + Ctx.Slot().SourceName);
			const FRJ Defaults = DefaultExport.Get(TEXT("Properties"));
			const bool bAutoCompile = BP->GetAutoVMRecompile();
			BP->SetAutoVMRecompile(false);
			RestoreRigHierarchy(Ctx, BP, FindRigExport(Ctx, Defaults.Get(TEXT("DynamicHierarchy")), TEXT("RigHierarchy")));
			RestoreSettings(Ctx, BP, Defaults);
			const FRJ Settings = Ctx.Settings().Section(TEXT("blueprints"));
			if (Settings.GetBool(TEXT("import_variables"), true) && RestoreVariables(Ctx, BP))
				FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipGarbageCollection);
			if (Settings.GetBool(TEXT("import_logic"), true)) RestoreGraph(Ctx, BP, Defaults);
			BP->PropagateHierarchyFromBPToInstances();
			BP->RecompileVM();
			BP->SetAutoVMRecompile(bAutoCompile);
			Ctx.Slot().Object = BP->GeneratedClass;
			if (BP->GeneratedClass && Settings.GetBool(TEXT("import_defaults"), true))
			{
				FRigDefaultFilter Filter;
				Ctx.Session.ApplyProperties(BP->GeneratedClass->GetDefaultObject(), Defaults, &Ctx.Package, &Filter);
			}
			BP->MarkPackageDirty();
			return BP->GeneratedClass != nullptr;
		}

	private:
		static bool RestoreVariables(FBuildContext& Ctx, UControlRigBlueprint* BP)
		{
			bool bAdded = false;
			for (const FRJ& Property : PropertyList(Ctx, Ctx.Json()))
			{
				const FName Name(*Property.GetString(TEXT("Name")));
				if (Name.IsNone() || FBlueprintEditorUtils::FindNewVariableIndex(BP, Name) != INDEX_NONE) continue;
				FEdGraphPinType Pin;
				if (!PinTypeFromJson(Ctx, Property, Pin) || !FBlueprintEditorUtils::AddMemberVariable(BP, Name, Pin))
				{
					Ctx.Warn(FString::Printf(TEXT("Control Rig variable %s could not be added"), *Name.ToString()));
					continue;
				}
				FBPVariableDescription& Variable = BP->NewVariables[FBlueprintEditorUtils::FindNewVariableIndex(BP, Name)];
				const FString Flags = Property.GetString(TEXT("PropertyFlags"));
				if (Flags.Contains(TEXT("Edit")) && !Flags.Contains(TEXT("DisableEditOnInstance"))) Variable.PropertyFlags &= ~CPF_DisableEditOnInstance;
				if (Flags.Contains(TEXT("BlueprintReadOnly"))) Variable.PropertyFlags |= CPF_BlueprintReadOnly;
				bAdded = true;
			}
			return bAdded;
		}

		static void RestoreSettings(FBuildContext& Ctx, UControlRigBlueprint* BP, FRJ Defaults)
		{
			FRJ Preview = Ctx.Json().Get(TEXT("PreviewSkeletalMesh"));
			if (!Preview) Preview = Ctx.Json().Get(TEXT("Properties")).Get(TEXT("PreviewSkeletalMesh"));
			if (!Preview) Preview = Defaults.Get(TEXT("PreviewSkeletalMesh"));
			USkeletalMesh* Mesh = Cast<USkeletalMesh>(Ctx.Session.ResolveReference(Preview, &Ctx.Package));
			const FString PreviewPath = Preview.IsString() ? Preview.Str() : Preview.GetString(TEXT("AssetPathName"));
			if (!Mesh && !PreviewPath.IsEmpty() && PreviewPath != TEXT("None")) Mesh = LoadObject<USkeletalMesh>(nullptr, *Ctx.Session.RemapSoftPath(PreviewPath));
			if (Mesh) BP->SetPreviewMesh(Mesh, false);
			const FRJ Libraries = Defaults.Get(TEXT("ShapeLibraries"));
			TArray<TSoftObjectPtr<UControlRigShapeLibrary>> Paths;
			for (int32 I = 0; I < Libraries.Num(); ++I)
			{
				const FString Path = Libraries[I].GetString(TEXT("AssetPathName"));
				if (!Path.IsEmpty() && Path != TEXT("None")) Paths.Emplace(FSoftObjectPath(Ctx.Session.RemapSoftPath(Path)));
			}
			if (!Paths.IsEmpty()) BP->ShapeLibraries = MoveTemp(Paths);
		}

		static void RestoreGraph(FBuildContext& Ctx, UControlRigBlueprint* BP, FRJ Defaults)
		{
			FRJ Vm = FindRigExport(Ctx, Defaults.Get(TEXT("VM")), TEXT("RigVM"));
			if (!Vm.Get(TEXT("ByteCodeStorage")).Get(TEXT("Instructions")).Num()) Vm = Ctx.Json().Get(TEXT("VM"));
			if (!Vm.IsObject()) { Ctx.Warn(TEXT("Control Rig bytecode did not decode")); return; }
			RefractionRig::RestoreGraph(Ctx, *BP, Vm);

			if (const URigVMGraph* Model = BP->GetDefaultModel())
				for (const URigVMNode* Node : Model->GetNodes()) if (Node->IsLoopNode())
				{
					BP->RigGraphDisplaySettings.NodeRunLimit = FMath::Max(BP->RigGraphDisplaySettings.NodeRunLimit, BP->GetHierarchy()->Num());
					break;
				}
		}
	};
}

REFRACTION_BUILDER("ControlRigBlueprintGeneratedClass", FControlRigBuilder);
REFRACTION_BUILDER("RigVMBlueprintGeneratedClass", FControlRigBuilder);
