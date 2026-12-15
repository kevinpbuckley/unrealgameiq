// Copyright Buckley Builds LLC. All Rights Reserved.

#include "GameIQAssetCommandlet.h"
#include "GameIQActorMaterials.h"

#include "Animation/Skeleton.h"
#include "AssetRegistry/ARFilter.h"
#include "Components/ActorComponent.h"
#include "Components/LightComponent.h"
#include "Components/PointLightComponent.h"
#include "Components/SpotLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "EnhancedActionKeyMapping.h"
#include "Engine/Light.h"
#include "Engine/StaticMeshActor.h"
#include "InputAction.h"
#include "InputMappingContext.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnable.h"
#include "Sections/MovieSceneAudioSection.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieSceneSkeletalAnimationSection.h"
#include "Sections/MovieSceneSubSection.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Dom/JsonObject.h"
#include "Engine/DataTable.h"
#include "Engine/EngineTypes.h"
#include "Engine/Level.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "GameIQFileWalk.h"
#include "GameIQHash.h"
#include "GameIQJson.h"
#include "GameIQPaths.h"
#include "GameIQStore.h"
#include "GameIQTextUtil.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformTime.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterface.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "UObject/Field.h"
#include "UObject/Package.h"
#include "UObject/PropertyPortFlags.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"

DEFINE_LOG_CATEGORY_STATIC(LogGameIQAssets, Log, All);

namespace
{
	const TCHAR* AssetsProducer = TEXT("gameiq-ue-assets@0.1.0");
	constexpr int32 MaxActorEntitiesPerLevel = 500; // list this many actors; always aggregate counts

	/** Stable Game IQ id for a loaded asset, from its package name: asset:/Game/Path/Name. */
	FString AssetIdOf(const UObject* Obj)
	{
		return Obj ? FString::Printf(TEXT("asset:%s"), *Obj->GetOutermost()->GetName()) : FString();
	}

	bool IsProjectObject(const UObject* Obj)
	{
		return Obj && Obj->GetOutermost()->GetName().StartsWith(TEXT("/Game"));
	}

	// Accumulators handed to each recipe.
	struct FOut
	{
		TArray<TSharedPtr<FJsonValue>>& Entities;
		TArray<TSharedPtr<FJsonValue>>& Edges;
		TArray<TSharedPtr<FJsonValue>>& Chunks;
	};

	void AddSummary(FOut& O, const FString& AssetId, const FString& Text)
	{
		O.Chunks.Add(MakeShared<FJsonValueObject>(
			GameIQ::MakeChunk(FString::Printf(TEXT("%s#summary"), *AssetId), AssetId, TEXT("recipe-summary"), Text)));
	}

	/**
	 * Generic fallback for a LOADED asset without a bespoke recipe. Reflects the asset's top-level
	 * UPROPERTYs into a bounded property bag via ExportTextItem_Direct, and turns object-reference
	 * properties into `references` edges. Only used where an object is already in memory (the save
	 * hook); the commandlet's bulk path uses the no-load ExtractFromTags below instead.
	 */
	FString GenericReflectionSummary(FOut& O, const UObject* Asset, const FString& Id)
	{
		TArray<FString> Lines;
		int32 Count = 0;
		for (TFieldIterator<FProperty> It(Asset->GetClass()); It && Count < 40; ++It)
		{
			const FProperty* Prop = *It;
			if (Prop->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated)) { continue; }

			if (const FObjectPropertyBase* ObjProp = CastField<FObjectPropertyBase>(Prop))
			{
				UObject* Ref = ObjProp->GetObjectPropertyValue(ObjProp->ContainerPtrToValuePtr<void>(Asset));
				// Subobjects of the asset's own package (ThumbnailInfo, InternalCollection, …) are
				// not a relationship — they produced 418 self-edges that hid unused assets (issue #31).
				if (Ref && IsProjectObject(Ref) && Ref->GetOutermost() != Asset->GetOutermost())
				{
					Lines.Add(FString::Printf(TEXT("%s=%s"), *Prop->GetName(), *Ref->GetName()));
					O.Edges.Add(MakeShared<FJsonValueObject>(
						GameIQ::MakeEdge(Id, AssetIdOf(Ref), TEXT("references"), Prop->GetName())));
					++Count;
				}
				continue;
			}

			if (Prop->IsA<FNumericProperty>() || Prop->IsA<FBoolProperty>() || Prop->IsA<FNameProperty>() ||
				Prop->IsA<FStrProperty>() || Prop->IsA<FEnumProperty>() || Prop->IsA<FByteProperty>())
			{
				FString Value;
				Prop->ExportTextItem_Direct(Value, Prop->ContainerPtrToValuePtr<void>(Asset), nullptr,
					const_cast<UObject*>(Asset), PPF_None);
				Value = GameIQ::OneLine(Value);
				if (Value.Len() > 0 && Value.Len() < 60)
				{
					Lines.Add(FString::Printf(TEXT("%s=%s"), *Prop->GetName(), *Value));
					++Count;
				}
			}
		}
		return FString::Join(Lines, TEXT(", "));
	}

	/** Parse an AssetRegistry tag value that references an object — "/Game/Path/Asset.Asset" or
	 *  "Class'/Game/Path/Asset.Asset'" — down to its /Game package name. Empty if it's not one. */
	FString PackageFromTagValue(const FString& Raw)
	{
		FString S = Raw;
		int32 Quote;
		if (S.FindChar(TEXT('\''), Quote)) { S = S.Mid(Quote + 1); S.RemoveFromEnd(TEXT("'")); }
		if (!S.StartsWith(TEXT("/Game"))) { return FString(); }
		int32 Dot;
		if (S.FindChar(TEXT('.'), Dot)) { S.LeftInline(Dot); }
		return S;
	}

	/**
	 * No-load extraction from AssetRegistry tags alone, for every asset class without a bespoke
	 * recipe (design §5.1's "shallow coverage for free" — Niagara, sounds, anim assets, physics,
	 * data assets, marketplace types, …) and for assets under a `shallowPaths` prefix. The tags
	 * carry the class's own registry-published summary values; object-path tag values become
	 * typed `references` edges (an AnimSequence's Skeleton tag becomes `uses-skeleton`). Deep
	 * dependency coverage is already guaranteed by the Tier 0 registry export, so skipping the
	 * UObject load here loses nothing structural — it removes the single biggest cost of a full
	 * rebuild (synchronously loading tens of thousands of assets).
	 */
	void ExtractFromTags(FOut& O, const FAssetData& Data, const FString& Id, const FString& Name)
	{
		const FString ClassName = Data.AssetClassPath.GetAssetName().ToString();

		TArray<FString> Lines;
		int32 Count = 0;
		for (const TPair<FName, FAssetTagValueRef>& Tag : Data.TagsAndValues)
		{
			if (Count >= 12) { break; }
			const FString Key = Tag.Key.ToString();
			// Editor bookkeeping tags that never answer a project question.
			if (Key == TEXT("FiBData") || Key == TEXT("AssetImportData") || Key == TEXT("PrimaryAssetType") ||
				Key == TEXT("PrimaryAssetName") || Key.StartsWith(TEXT("Blueprint")))
			{
				continue;
			}
			const FString Value = Tag.Value.AsString();
			if (Value.IsEmpty() || Value.Len() > 96) { continue; }

			const FString RefPackage = PackageFromTagValue(Value);
			if (!RefPackage.IsEmpty() && RefPackage == Data.PackageName.ToString()) { continue; } // self, not a relation
			if (!RefPackage.IsEmpty())
			{
				const FString RefName = FPaths::GetBaseFilename(RefPackage);
				// Semantic edge where the tag name tells us the relation; generic references otherwise.
				const bool bSkeleton = Key == TEXT("Skeleton");
				O.Edges.Add(MakeShared<FJsonValueObject>(GameIQ::MakeEdge(
					Id, FString::Printf(TEXT("asset:%s"), *RefPackage),
					bSkeleton ? TEXT("uses-skeleton") : TEXT("references"), Key)));
				Lines.Add(FString::Printf(TEXT("%s=%s"), *Key, *RefName));
				++Count;
				continue;
			}

			Lines.Add(FString::Printf(TEXT("%s=%s"), *Key, *GameIQ::OneLine(Value)));
			++Count;
		}

		AddSummary(O, Id, Lines.Num() == 0
			? FString::Printf(TEXT("%s (%s)"), *Name, *ClassName)
			: FString::Printf(TEXT("%s (%s)\n%s"), *Name, *ClassName, *FString::Join(Lines, TEXT(", "))));
	}

	void RecipeStaticMesh(FOut& O, const UStaticMesh* Mesh, const FString& Id, const FString& Name, const FAssetData* RegistryData)
	{
		const int32 LODs = Mesh->GetNumLODs();
		// Triangle count: prefer the registry tag (published at save time, no derived data),
		// fall back to render data only when it's already built — never force a DDC build for a stat.
		int32 Tris = 0;
		FString TagTris;
		if (RegistryData && RegistryData->GetTagValue(FName(TEXT("Triangles")), TagTris))
		{
			Tris = FCString::Atoi(*TagTris);
		}
		if (Tris == 0 && Mesh->HasValidRenderData() && LODs > 0)
		{
			Tris = Mesh->GetNumTriangles(0);
		}
		const TArray<FStaticMaterial>& Mats = Mesh->GetStaticMaterials();
		TArray<FString> MatNames;
		for (const FStaticMaterial& M : Mats)
		{
			if (M.MaterialInterface)
			{
				MatNames.Add(M.MaterialInterface->GetName());
				O.Edges.Add(MakeShared<FJsonValueObject>(
					GameIQ::MakeEdge(Id, AssetIdOf(M.MaterialInterface), TEXT("uses-material"))));
			}
		}
		AddSummary(O, Id, FString::Printf(TEXT("%s (StaticMesh)\nLODs: %d, Triangles(LOD0): %d, Material slots: %d\nMaterials: %s"),
			*Name, LODs, Tris, Mats.Num(), *FString::Join(MatNames, TEXT(", "))));
	}

	void RecipeSkeletalMesh(FOut& O, const USkeletalMesh* Mesh, const FString& Id, const FString& Name)
	{
		const USkeleton* Skel = Mesh->GetSkeleton();
		const TArray<FSkeletalMaterial>& Mats = Mesh->GetMaterials();
		TArray<FString> MatNames;
		for (const FSkeletalMaterial& M : Mats)
		{
			if (M.MaterialInterface)
			{
				MatNames.Add(M.MaterialInterface->GetName());
				O.Edges.Add(MakeShared<FJsonValueObject>(
					GameIQ::MakeEdge(Id, AssetIdOf(M.MaterialInterface), TEXT("uses-material"))));
			}
		}
		if (Skel)
		{
			O.Edges.Add(MakeShared<FJsonValueObject>(
				GameIQ::MakeEdge(Id, AssetIdOf(Skel), TEXT("uses-skeleton"))));
		}
		AddSummary(O, Id, FString::Printf(TEXT("%s (SkeletalMesh)\nSkeleton: %s, LODs: %d, Material slots: %d\nMaterials: %s"),
			*Name, Skel ? *Skel->GetName() : TEXT("none"), Mesh->GetLODNum(), Mats.Num(), *FString::Join(MatNames, TEXT(", "))));
	}

	void RecipeTexture(FOut& O, const UTexture2D* Tex, const FString& Id, const FString& Name)
	{
		AddSummary(O, Id, FString::Printf(TEXT("%s (Texture2D)\n%dx%d"), *Name, Tex->GetSizeX(), Tex->GetSizeY()));
	}

	/**
	 * Texture2D's summary only needs its dimensions, which the AssetRegistry already publishes
	 * as the `Dimensions` tag ("WxH", e.g. "2048x2048" — confirmed live against a running 5.8
	 * editor) — so it never needs a full UObject load. Mirrors RecipeTexture's summary text
	 * exactly, from FAssetData alone. Returns false (caller falls back to a full load) if the
	 * tag is missing or unparseable.
	 */
	bool ExtractTextureNoLoad(FOut& O, const FAssetData& Data, const FString& Id, const FString& Name)
	{
		FString Dims, WStr, HStr;
		if (!Data.GetTagValue(TEXT("Dimensions"), Dims) || !Dims.Split(TEXT("x"), &WStr, &HStr, ESearchCase::IgnoreCase))
		{
			return false;
		}
		AddSummary(O, Id, FString::Printf(TEXT("%s (Texture2D)\n%dx%d"), *Name, FCString::Atoi(*WStr), FCString::Atoi(*HStr)));
		return true;
	}

	void RecipeSkeleton(FOut& O, const USkeleton* Skel, const FString& Id, const FString& Name)
	{
		AddSummary(O, Id, FString::Printf(TEXT("%s (Skeleton)\nBones: %d"), *Name, Skel->GetReferenceSkeleton().GetNum()));
	}

	/** One DataTable cell as readable text: FText/FString/FName verbatim, everything else exported. */
	FString CellText(const FProperty* Prop, const void* Row, UObject* Owner)
	{
		const void* Val = Prop->ContainerPtrToValuePtr<void>(Row);
		if (const FTextProperty* TP = CastField<FTextProperty>(Prop)) { return TP->GetPropertyValue(Val).ToString(); }
		if (const FStrProperty* SP = CastField<FStrProperty>(Prop)) { return SP->GetPropertyValue(Val); }
		if (const FNameProperty* NP = CastField<FNameProperty>(Prop)) { return NP->GetPropertyValue(Val).ToString(); }
		FString Out;
		Prop->ExportTextItem_Direct(Out, Val, nullptr, Owner, PPF_None);
		return Out;
	}

	/**
	 * DataTable recipe (issue #32): the summary, plus every row as a searchable `datatable-row`
	 * child entity whose chunk holds the row's cells ("where is this line of dialogue" now finds the
	 * row), and `references` edges from the row to each /Game asset its cells name (soft or hard
	 * references, nested structs and arrays included), so a sound or animation used only through a
	 * table no longer reads as unused. Rows are capped; the summary always carries the full count.
	 */
	void RecipeDataTable(FOut& O, const UDataTable* Table, const FString& Id, const FString& Name)
	{
		constexpr int32 MaxRows = 5000;
		constexpr int32 MaxRowChars = 2000;
		const UScriptStruct* RowStruct = Table->GetRowStruct();
		const TArray<FName> RowNames = Table->GetRowNames();
		AddSummary(O, Id, FString::Printf(TEXT("%s (DataTable)\nRow struct: %s, Rows: %d%s"),
			*Name, RowStruct ? *RowStruct->GetName() : TEXT("none"), RowNames.Num(),
			RowNames.Num() > MaxRows ? *FString::Printf(TEXT(" (first %d indexed as rows)"), MaxRows) : TEXT("")));
		if (!RowStruct) { return; }

		// The row struct is usually a C++ USTRUCT: link the table to it ("which tables use FMyRow").
		if (RowStruct->IsNative())
		{
			O.Edges.Add(MakeShared<FJsonValueObject>(GameIQ::MakeEdge(
				Id, FString::Printf(TEXT("cpp:%s"), *RowStruct->GetName()), TEXT("references"), TEXT("RowStruct"))));
		}

		const FString PackagePath = Table->GetOutermost()->GetName();
		UObject* Owner = const_cast<UDataTable*>(Table);
		int32 Emitted = 0;
		for (const TPair<FName, uint8*>& Pair : Table->GetRowMap())
		{
			if (Emitted++ >= MaxRows || !Pair.Value) { break; }
			const FString RowName = Pair.Key.ToString();
			const FString RowId = FString::Printf(TEXT("%s::row::%s"), *Id, *RowName);

			TArray<FString> Cells;
			TSharedRef<FJsonObject> Detail = MakeShared<FJsonObject>();
			Detail->SetStringField(TEXT("table"), Name);
			Detail->SetStringField(TEXT("rowStruct"), RowStruct->GetName());
			TSet<FString> Linked;
			for (TFieldIterator<FProperty> It(RowStruct); It; ++It)
			{
				const FProperty* Prop = *It;
				const FString Value = GameIQ::OneLine(CellText(Prop, Pair.Value, Owner));
				if (Value.IsEmpty()) { continue; }
				const FString Column = Prop->GetAuthoredName();
				Cells.Add(FString::Printf(TEXT("%s=%s"), *Column, *Value));
				if (Value.Len() <= 200) { Detail->SetStringField(Column, Value); }
				for (const FString& Package : GameIQPaths::FindPackages(Value))
				{
					if (Package == PackagePath || Linked.Contains(Package)) { continue; }
					Linked.Add(Package);
					O.Edges.Add(MakeShared<FJsonValueObject>(GameIQ::MakeEdge(
						RowId, FString::Printf(TEXT("asset:%s"), *Package), TEXT("references"), Column)));
				}
			}
			const FString Body = FString::Join(Cells, TEXT("; "));
			O.Entities.Add(MakeShared<FJsonValueObject>(GameIQ::MakeEntity(
				RowId, TEXT("datatable-row"), RowName, PackagePath, TEXT("asset"), Id,
				FString::Printf(TEXT("%s row %s"), *Name, *RowName), Detail)));
			O.Chunks.Add(MakeShared<FJsonValueObject>(GameIQ::MakeChunk(
				RowId + TEXT("#row"), RowId, TEXT("datatable-row"),
				FString::Printf(TEXT("%s row %s\n%s"), *Name, *RowName, *Body).Left(MaxRowChars))));
		}
	}

	void RecipeMaterial(FOut& O, const UMaterialInterface* Mat, const FString& Id, const FString& Name)
	{
		FString Blend = FString::FromInt(static_cast<int32>(Mat->GetBlendMode()));
		if (const UEnum* BlendEnum = StaticEnum<EBlendMode>())
		{
			Blend = BlendEnum->GetNameStringByValue(static_cast<int64>(Mat->GetBlendMode()));
		}

		TArray<UTexture*> Textures;
		Mat->GetUsedTextures(Textures);
		TArray<FString> TexNames;
		for (const UTexture* Tex : Textures)
		{
			if (Tex && IsProjectObject(Tex))
			{
				TexNames.Add(Tex->GetName());
				O.Edges.Add(MakeShared<FJsonValueObject>(
					GameIQ::MakeEdge(Id, AssetIdOf(Tex), TEXT("uses-texture"))));
			}
		}

		FString ParentLine;
		const bool bIsInstance = Mat->IsA<UMaterialInstance>();
		if (const UMaterialInstance* MI = Cast<UMaterialInstance>(Mat))
		{
			if (MI->Parent)
			{
				O.Edges.Add(MakeShared<FJsonValueObject>(
					GameIQ::MakeEdge(Id, AssetIdOf(MI->Parent), TEXT("references"), TEXT("parent"))));
				ParentLine = FString::Printf(TEXT("Parent: %s\n"), *MI->Parent->GetName());
			}
			// Overridden texture parameters are serialized (readable headless, unlike GetUsedTextures).
			for (const FTextureParameterValue& TP : MI->TextureParameterValues)
			{
				if (TP.ParameterValue && IsProjectObject(TP.ParameterValue))
				{
					TexNames.Add(FString::Printf(TEXT("%s=%s"), *TP.ParameterInfo.Name.ToString(), *TP.ParameterValue->GetName()));
					O.Edges.Add(MakeShared<FJsonValueObject>(GameIQ::MakeEdge(
						Id, AssetIdOf(TP.ParameterValue), TEXT("uses-texture"), TP.ParameterInfo.Name.ToString())));
				}
			}
		}

		AddSummary(O, Id, FString::Printf(TEXT("%s (%s)\n%sBlend: %s, TwoSided: %s, Textures: %d\n%s"),
			*Name, bIsInstance ? TEXT("MaterialInstance") : TEXT("Material"), *ParentLine, *Blend,
			Mat->IsTwoSided() ? TEXT("yes") : TEXT("no"), TexNames.Num(), *FString::Join(TexNames, TEXT(", "))));
	}

	/** InputMappingContext — the key→action bindings (Enhanced Input), with each mapping's
	 *  modifiers ([Negate,SwizzleAxis]) and triggers ((Pressed)) so the full control scheme is
	 *  answerable from the index without loading the asset. */
	void RecipeInputMappingContext(FOut& O, const UInputMappingContext* IMC, const FString& Id, const FString& Name)
	{
		auto ShortNames = [](const auto& Objects, const TCHAR* Prefix) -> FString
		{
			TArray<FString> Names;
			for (const auto& Obj : Objects)
			{
				if (!Obj) { continue; }
				FString N = Obj->GetClass()->GetName();
				N.RemoveFromStart(Prefix);
				Names.Add(N);
			}
			return FString::Join(Names, TEXT(","));
		};

		TArray<FString> Lines;
		for (const FEnhancedActionKeyMapping& M : IMC->GetMappings())
		{
			const FString ActionName = M.Action ? M.Action->GetName() : TEXT("<none>");
			const FString Mods = ShortNames(M.Modifiers, TEXT("InputModifier"));
			const FString Trigs = ShortNames(M.Triggers, TEXT("InputTrigger"));
			Lines.Add(FString::Printf(TEXT("%s <- %s%s%s"), *ActionName, *M.Key.ToString(),
				Mods.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" [%s]"), *Mods),
				Trigs.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" (%s)"), *Trigs)));
			if (M.Action)
			{
				O.Edges.Add(MakeShared<FJsonValueObject>(
					GameIQ::MakeEdge(Id, AssetIdOf(M.Action), TEXT("references"), TEXT("maps"))));
			}
		}
		AddSummary(O, Id, FString::Printf(TEXT("%s (InputMappingContext)\nMappings (%d):\n%s"),
			*Name, IMC->GetMappings().Num(), *FString::Join(Lines, TEXT("\n"))));
	}

	/** InputAction — the value type of a mappable action. */
	void RecipeInputAction(FOut& O, const UInputAction* IA, const FString& Id, const FString& Name)
	{
		const UEnum* ValueEnum = StaticEnum<EInputActionValueType>();
		const FString ValueType = ValueEnum
			? ValueEnum->GetNameStringByValue(static_cast<int64>(IA->ValueType))
			: FString::FromInt(static_cast<int32>(IA->ValueType));
		AddSummary(O, Id, FString::Printf(TEXT("%s (InputAction)\nValueType: %s"), *Name, *ValueType));
	}

	/**
	 * Reflect the edit-exposed UPROPERTYs of `Struct` over `Container`, emitting only the ones that
	 * DIFFER from `Default` (i.e. actually configured, not engine defaults) as `name=value` lines +
	 * detail JSON fields, and asset object-references as `references` edges. Recurses one level into
	 * structs so nested overrides (e.g. FPostProcessSettings) are captured. `Budget` bounds the total.
	 */
	void ReflectConfiguredProps(
		FOut& O, const FString& OwnerId, UObject* Parent, const UStruct* Struct,
		const void* Container, const void* Default, const FString& Prefix,
		TArray<FString>& Lines, TSharedRef<FJsonObject>& OutJson, int32& Budget, int32 Depth)
	{
		// Noise that differs from defaults on every placed actor but says nothing about configuration:
		// transforms (already captured as `location`), attachment plumbing, tag arrays, heavy sub-structs.
		static const TSet<FString> Skip = {
			TEXT("RelativeLocation"), TEXT("RelativeRotation"), TEXT("RelativeScale3D"),
			TEXT("RootComponent"), TEXT("AttachParent"), TEXT("AttachSocketName"),
			TEXT("BodyInstance"), TEXT("ComponentTags"), TEXT("Tags"), TEXT("AssetImportData"),
			TEXT("BlueprintCreatedComponents"), TEXT("InstanceComponents") };

		for (TFieldIterator<FProperty> It(Struct); It && Budget > 0; ++It)
		{
			const FProperty* Prop = *It;
			if (Prop->HasAnyPropertyFlags(CPF_Transient | CPF_Deprecated)) { continue; }
			if (!Prop->HasAnyPropertyFlags(CPF_Edit)) { continue; } // only user-facing settings
			if (Skip.Contains(Prop->GetName())) { continue; }
			// Materials set on a mesh component are linked by ActorMaterials (as uses-material) for every
			// component; reflecting them here too would add a second, first-component-only edge.
			if (Struct->IsChildOf(UMeshComponent::StaticClass()) && Prop->GetFName() == TEXT("OverlayMaterial"))
			{
				continue;
			}

			const void* Val = Prop->ContainerPtrToValuePtr<void>(Container);
			const void* Def = Default ? Prop->ContainerPtrToValuePtr<void>(Default) : nullptr;
			if (Def && Prop->Identical(Val, Def, PPF_None)) { continue; } // unchanged from the default

			const FString Field = Prefix.IsEmpty() ? Prop->GetName() : Prefix + TEXT(".") + Prop->GetName();

			// Object references → edge + name, but only to real assets (skip components/actors/levels).
			if (const FObjectPropertyBase* ObjProp = CastField<FObjectPropertyBase>(Prop))
			{
				UObject* Ref = ObjProp->GetObjectPropertyValue(Val);
				if (Ref && Ref->IsAsset() && IsProjectObject(Ref))
				{
					Lines.Add(FString::Printf(TEXT("%s=%s"), *Field, *Ref->GetName()));
					OutJson->SetStringField(Field, Ref->GetName());
					O.Edges.Add(MakeShared<FJsonValueObject>(
						GameIQ::MakeEdge(OwnerId, AssetIdOf(Ref), TEXT("references"), Prop->GetName())));
					--Budget;
				}
				continue;
			}

			if (Prop->IsA<FNumericProperty>() || Prop->IsA<FBoolProperty>() || Prop->IsA<FNameProperty>() ||
				Prop->IsA<FStrProperty>() || Prop->IsA<FEnumProperty>() || Prop->IsA<FByteProperty>())
			{
				FString Value;
				Prop->ExportTextItem_Direct(Value, Val, /*Default=*/nullptr, Parent, PPF_None);
				Value = GameIQ::OneLine(Value);
				if (Value.Len() > 0 && Value.Len() < 80)
				{
					Lines.Add(FString::Printf(TEXT("%s=%s"), *Field, *Value));
					OutJson->SetStringField(Field, Value);
					--Budget;
				}
				continue;
			}

			// One-level struct dive so nested overrides (FPostProcessSettings, FLinearColor, …) surface.
			if (Depth < 1)
			{
				if (const FStructProperty* SP = CastField<FStructProperty>(Prop))
				{
					ReflectConfiguredProps(O, OwnerId, Parent, SP->Struct, Val, Def, Field, Lines, OutJson, Budget, Depth + 1);
				}
			}
		}
	}

	/**
	 * Reflection-based detail for any actor class without a bespoke recipe (SkyLight, SkyAtmosphere,
	 * ExponentialHeightFog, VolumetricCloud, PostProcessVolume, Landscape, …). Captures the actor's own
	 * configured (non-default) properties plus those of each distinct component class. Returns a compact
	 * `name=value` string, or an explicit "engine defaults" marker when nothing was configured — so
	 * callers can tell "uses engine defaults" apart from "unindexed". (issue #1)
	 */
	FString GenericActorDetail(FOut& O, const AActor* Actor, const FString& ActorId, TSharedRef<FJsonObject>& OutJson)
	{
		TArray<FString> Lines;
		int32 Budget = 28;
		UObject* Parent = const_cast<AActor*>(Actor);

		// The actor's own overrides (e.g. APostProcessVolume::Settings/Priority/bUnbound).
		ReflectConfiguredProps(O, ActorId, Parent, Actor->GetClass(), Actor, Actor->GetArchetype(),
			FString(), Lines, OutJson, Budget, 0);

		// Each distinct component class' overrides (SkyLight/Fog/Atmosphere/Cloud settings live here).
		// Dedupe by class so a Landscape's many identical components don't flood the budget.
		TSet<FName> SeenClasses;
		TArray<UActorComponent*> Comps;
		Actor->GetComponents(Comps);
		for (UActorComponent* Comp : Comps)
		{
			if (!Comp || Budget <= 0) { continue; }
			if (SeenClasses.Contains(Comp->GetClass()->GetFName())) { continue; }
			SeenClasses.Add(Comp->GetClass()->GetFName());
			const UObject* Arch = Comp->GetArchetype();
			const FString CompPrefix = Comp->GetClass()->GetName().Replace(TEXT("Component"), TEXT(""));
			ReflectConfiguredProps(O, ActorId, Comp, Comp->GetClass(), Comp,
				Arch ? Arch : Comp->GetClass()->GetDefaultObject(), CompPrefix, Lines, OutJson, Budget, 0);
		}

		if (Lines.Num() == 0)
		{
			// Explicit, machine-readable: this actor was indexed and genuinely uses engine defaults.
			OutJson->SetBoolField(TEXT("usesEngineDefaults"), true);
			return TEXT("engine defaults");
		}
		return FString::Join(Lines, TEXT(" "));
	}

	/**
	 * Materials the actor sets on its own mesh components (slot overrides, overlays): one `uses-material`
	 * edge actor -> material per distinct project material (`via` material-override / overlay-material),
	 * so "what uses this material" names the actor, also in World Partition levels whose actor packages
	 * the registry pass skips. Listed in the detail as `materials` (component, slot, kind, material).
	 * Returns `materials=A,B` for the searchable chunk, or empty.
	 */
	bool IsLinkableMaterial(const UMaterialInterface* Mat) { return Mat->IsAsset() && IsProjectObject(Mat); }

	FString ActorMaterials(FOut& O, const AActor* Actor, const FString& ActorId, TSharedRef<FJsonObject>& OutJson)
	{
		const TArray<GameIQActorMaterials::FEntry> Found = GameIQActorMaterials::Collect(Actor, IsLinkableMaterial);
		if (Found.Num() == 0) { return FString(); }

		constexpr int32 MaxListed = 32; // detail rows; edges are per distinct material and never capped
		TArray<TSharedPtr<FJsonValue>> Rows;
		TSet<FString> Linked; // target ids: one edge per material, first kind wins
		TArray<FString> Names;
		for (const GameIQActorMaterials::FEntry& E : Found)
		{
			if (Rows.Num() < MaxListed)
			{
				TSharedRef<FJsonObject> Row = MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("component"), E.Component);
				Row->SetStringField(TEXT("kind"), E.Kind);
				if (E.Slot != INDEX_NONE) { Row->SetNumberField(TEXT("slot"), E.Slot); }
				Row->SetStringField(TEXT("material"), E.Material->GetName());
				Rows.Add(MakeShared<FJsonValueObject>(Row));
			}
			const FString MatId = AssetIdOf(E.Material);
			if (Linked.Contains(MatId)) { continue; }
			Linked.Add(MatId);
			if (Names.Num() < MaxListed) { Names.Add(E.Material->GetName()); }
			O.Edges.Add(MakeShared<FJsonValueObject>(
				GameIQ::MakeEdge(ActorId, MatId, TEXT("uses-material"), E.Kind)));
		}
		OutJson->SetArrayField(TEXT("materials"), Rows);
		if (Found.Num() > Rows.Num()) { OutJson->SetNumberField(TEXT("materialsTotal"), Found.Num()); }
		return FString::Printf(TEXT("materials=%s"), *FString::Join(Names, TEXT(",")));
	}

	/** Type-specific one-line detail for a placed actor (lights, static meshes), for the searchable chunk. */
	FString ActorDetail(FOut& O, const AActor* Actor, const FString& ActorId, TSharedRef<FJsonObject>& OutJson)
	{
		if (const ALight* Light = Cast<ALight>(Actor))
		{
			if (const ULightComponent* LC = Light->GetLightComponent())
			{
				const FColor Color = LC->LightColor;
				const FString Mob = StaticEnum<EComponentMobility::Type>()
					? StaticEnum<EComponentMobility::Type>()->GetNameStringByValue(static_cast<int64>(LC->Mobility))
					: FString();
				OutJson->SetNumberField(TEXT("intensity"), LC->Intensity);
				OutJson->SetStringField(TEXT("color"), FString::Printf(TEXT("%d,%d,%d"), Color.R, Color.G, Color.B));
				OutJson->SetStringField(TEXT("mobility"), Mob);
				OutJson->SetBoolField(TEXT("castShadows"), LC->CastShadows != 0);
				OutJson->SetBoolField(TEXT("visible"), LC->GetVisibleFlag());

				FString Extra;
				if (const UPointLightComponent* PLC = Cast<UPointLightComponent>(LC))
				{
					OutJson->SetNumberField(TEXT("attenuationRadius"), PLC->AttenuationRadius);
					Extra += FString::Printf(TEXT(" radius=%.0f"), PLC->AttenuationRadius);
					if (const USpotLightComponent* SLC = Cast<USpotLightComponent>(LC))
					{
						OutJson->SetNumberField(TEXT("outerConeAngle"), SLC->OuterConeAngle);
						Extra += FString::Printf(TEXT(" cone=%.0f"), SLC->OuterConeAngle);
					}
				}
				return FString::Printf(TEXT("intensity=%.0f color=%d,%d,%d mobility=%s shadows=%s visible=%s%s"),
					LC->Intensity, Color.R, Color.G, Color.B, *Mob,
					LC->CastShadows ? TEXT("yes") : TEXT("no"),
					LC->GetVisibleFlag() ? TEXT("yes") : TEXT("no"), *Extra);
			}
		}
		if (const AStaticMeshActor* SMA = Cast<AStaticMeshActor>(Actor))
		{
			if (const UStaticMeshComponent* SMC = SMA->GetStaticMeshComponent())
			{
				if (const UStaticMesh* Mesh = SMC->GetStaticMesh())
				{
					OutJson->SetStringField(TEXT("mesh"), Mesh->GetName());
					O.Edges.Add(MakeShared<FJsonValueObject>(
						GameIQ::MakeEdge(ActorId, AssetIdOf(Mesh), TEXT("references"), TEXT("mesh"))));
					return FString::Printf(TEXT("mesh=%s"), *Mesh->GetName());
				}
			}
		}
		// Everything else (SkyLight, SkyAtmosphere, fog, clouds, post-process, landscape, …) gets its
		// actual configured properties via reflection, so the index reflects the real level setup. (issue #1)
		return GenericActorDetail(O, Actor, ActorId, OutJson);
	}

	void RecipeLevel(FOut& O, UWorld* World, const FString& Id, const FString& Name, bool bIncludeExternalActors)
	{
		ULevel* Level = World->PersistentLevel;
		if (!Level) { return; }

		// Pass 1 — collect and count. Selection happens AFTER counting so the entity cap is spent
		// on class DIVERSITY (round-robin across classes, rarest first) instead of the first N in
		// level order: 700 rocks must not starve the one sky/light/gameplay actor an agent asks
		// about. (This was exactly how Ultra_Dynamic_Sky went missing from a 969-actor map.)
		TMap<FString, int32> ClassCounts;
		TMap<FString, TArray<const AActor*>> ByClass;
		TSet<const AActor*> Seen;
		int32 Total = 0;
		int32 SkippedInfra = 0;

		auto CollectActor = [&](const AActor* Actor)
		{
			if (!Actor) { return; }
			// OFPA actors can already be resident in Level->Actors — without this guard they were
			// counted twice while their identical entity id upserted to one row, inflating the
			// summary total against indexedActors (issue #15).
			if (Seen.Contains(Actor)) { return; }
			Seen.Add(Actor);
			++Total;
			const FString ClassName = Actor->GetClass()->GetName();
			ClassCounts.FindOrAdd(ClassName)++;

			// World Partition / editor-generated infrastructure is counted (in the summary) but not worth a
			// per-actor entity — it's derived, not authored, and would bury real actors under the cap.
			static const TSet<FString> DerivedInfra = {
				TEXT("WorldPartitionHLOD"), TEXT("WorldPartitionMiniMap"), TEXT("HLODActor") };
			if (DerivedInfra.Contains(ClassName)) { ++SkippedInfra; return; }

			ByClass.FindOrAdd(ClassName).Add(Actor);
		};

		for (const AActor* Actor : Level->Actors) { CollectActor(Actor); }

		// World Partition levels keep their real actors (lights, meshes, …) as One-File-Per-Actor
		// packages under __ExternalActors__, which are NOT in Level->Actors — so a naive walk sees
		// only WorldSettings/Brush/WorldDataLayers. Pull those packages from the Asset Registry and
		// extract each the same way, so a WP level's lights/actors become real, linked level-actor
		// entities with full detail instead of orphaned generic assets. (§12.12)
		// Skipped on the save-hook path (bIncludeExternalActors=false): loading hundreds of OFPA
		// packages mid-save would stall the editor; the build refreshes them instead.
		int32 External = 0;
		if (bIncludeExternalActors)
		{
			const FString LevelPackage = World->GetPackage()->GetName();
			const FString ExtPath = ULevel::GetExternalActorsPath(LevelPackage);
			if (!ExtPath.IsEmpty())
			{
				FAssetRegistryModule& ARM = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
				FARFilter Filter;
				Filter.PackagePaths.Add(FName(*ExtPath));
				Filter.bRecursivePaths = true;
				TArray<FAssetData> ExtAssets;
				ARM.Get().GetAssets(Filter, ExtAssets);
				for (const FAssetData& AD : ExtAssets)
				{
					if (AActor* Actor = Cast<AActor>(AD.GetAsset())) { CollectActor(Actor); ++External; }
				}
			}
		}

		// Pass 2 — one `places` edge per class (not per actor), and remember each class's target id
		// so listed actors can carry an `instance-of` edge to their Blueprint/C++ class entity.
		TMap<FString, FString> ClassTargetId;
		for (const TPair<FString, TArray<const AActor*>>& P : ByClass)
		{
			if (P.Value.Num() == 0) { continue; }
			const UClass* Cls = P.Value[0]->GetClass();
			const FString TargetId = Cls->ClassGeneratedBy
				? AssetIdOf(Cls->ClassGeneratedBy)
				: FString::Printf(TEXT("cpp:%s"), *P.Key);
			ClassTargetId.Add(P.Key, TargetId);
			O.Edges.Add(MakeShared<FJsonValueObject>(
				GameIQ::MakeEdge(Id, TargetId, TEXT("references"), TEXT("places"))));
		}

		// Emit one placed actor: a `level-actor` entity (with typed light/mesh detail), a
		// `placed-in-level` edge, an `instance-of` edge to its class, and a searchable chunk.
		auto EmitActor = [&](const AActor* Actor, const FString& ClassName)
		{
			const FString ActorLabel = Actor->GetActorNameOrLabel();
			const FString ActorId = FString::Printf(TEXT("%s::actor::%s"), *Id, *Actor->GetName());
			TSharedRef<FJsonObject> D = MakeShared<FJsonObject>();
			D->SetStringField(TEXT("class"), ClassName);
			D->SetStringField(TEXT("location"), Actor->GetActorLocation().ToString());
			FString Detail = ActorDetail(O, Actor, ActorId, D);
			const FString Materials = ActorMaterials(O, Actor, ActorId, D);
			if (!Materials.IsEmpty())
			{
				// GenericActorDetail cannot see these (it skips arrays): not "engine defaults" after all.
				bool bDefaults = false;
				if (D->TryGetBoolField(TEXT("usesEngineDefaults"), bDefaults) && bDefaults)
				{
					D->RemoveField(TEXT("usesEngineDefaults"));
					Detail.Reset();
				}
				Detail = Detail.IsEmpty() ? Materials : Detail + TEXT(" ") + Materials;
			}

			O.Entities.Add(MakeShared<FJsonValueObject>(GameIQ::MakeEntity(
				ActorId, TEXT("level-actor"), ActorLabel, Name, TEXT("asset"), Id,
				FString::Printf(TEXT("%s (%s)"), *ActorLabel, *ClassName), D)));
			O.Edges.Add(MakeShared<FJsonValueObject>(
				GameIQ::MakeEdge(ActorId, Id, TEXT("placed-in-level"))));
			if (const FString* ClsId = ClassTargetId.Find(ClassName))
			{
				O.Edges.Add(MakeShared<FJsonValueObject>(
					GameIQ::MakeEdge(ActorId, *ClsId, TEXT("instance-of"))));
			}
			// Per-actor chunk so placed actors are searchable by class/name. Include the camelCase-split
			// class ("Directional Light") so a plain search for "light" / "mesh" / "camera" matches the
			// compound class token (FTS indexes whole words).
			O.Chunks.Add(MakeShared<FJsonValueObject>(GameIQ::MakeChunk(
				FString::Printf(TEXT("%s#actor"), *ActorId), ActorId, TEXT("recipe-summary"),
				FString::Printf(TEXT("%s (%s / %s) in %s%s"), *ActorLabel, *ClassName, *GameIQText::SplitCamel(ClassName), *Name,
					Detail.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" — %s"), *Detail)))));
		};

		// Round-robin across classes, rarest classes first: every class gets its first actor listed
		// before any class gets its second, so the cap can never hide a whole class.
		TArray<FString> Ordered;
		ByClass.GetKeys(Ordered);
		Ordered.Sort([&ByClass](const FString& A, const FString& B)
		{
			const int32 NA = ByClass[A].Num(), NB = ByClass[B].Num();
			return NA != NB ? NA < NB : A < B;
		});
		int32 Listed = 0;
		TSet<const AActor*> Emitted;
		for (int32 Rank = 0; Listed < MaxActorEntitiesPerLevel; ++Rank)
		{
			bool bAnyThisRank = false;
			for (const FString& ClassName : Ordered)
			{
				const TArray<const AActor*>& Bucket = ByClass[ClassName];
				if (!Bucket.IsValidIndex(Rank)) { continue; }
				bAnyThisRank = true;
				EmitActor(Bucket[Rank], ClassName);
				Emitted.Add(Bucket[Rank]);
				if (++Listed >= MaxActorEntitiesPerLevel) { break; }
			}
			if (!bAnyThisRank) { break; }
		}

		// Actors past the cap get no entity, but the materials they set must not lose their user: in a
		// World Partition level nothing else (the registry pass skips actor packages) would name one.
		// Link the level instead, once per material, `via` unlisted-actor.
		if (Emitted.Num() < Total - SkippedInfra)
		{
			// Each material is checked once, however many unlisted actors share it.
			TSet<const UMaterialInterface*> Checked;
			auto FirstSight = [&Checked](const UMaterialInterface* Mat)
			{
				bool bSeen = false;
				Checked.Add(Mat, &bSeen);
				return !bSeen && IsLinkableMaterial(Mat);
			};
			TSet<FString> LevelLinked;
			for (const TPair<FString, TArray<const AActor*>>& P : ByClass)
			{
				for (const AActor* Actor : P.Value)
				{
					if (Emitted.Contains(Actor)) { continue; }
					for (const GameIQActorMaterials::FEntry& E : GameIQActorMaterials::Collect(Actor, FirstSight))
					{
						const FString MatId = AssetIdOf(E.Material);
						if (LevelLinked.Contains(MatId)) { continue; }
						LevelLinked.Add(MatId);
						O.Edges.Add(MakeShared<FJsonValueObject>(
							GameIQ::MakeEdge(Id, MatId, TEXT("uses-material"), TEXT("unlisted-actor"))));
					}
				}
			}
		}

		// Dedicated lighting/environment line so "how does lighting work in this map" resolves from
		// the level summary alone. Class-name match plus label match (a LevelInstance named
		// GraveYardLight is lighting even though its class isn't).
		auto IsEnvName = [](const FString& S)
		{
			static const TCHAR* Pats[] = { TEXT("Light"), TEXT("Sky"), TEXT("Fog"), TEXT("PostProcess"),
				TEXT("Cloud"), TEXT("Atmosphere"), TEXT("Weather"), TEXT("Lumen") };
			for (const TCHAR* P : Pats) { if (S.Contains(P)) { return true; } }
			return false;
		};
		TMap<FString, int32> EnvGroups;
		for (const TPair<FString, TArray<const AActor*>>& P : ByClass)
		{
			const bool bEnvClass = IsEnvName(P.Key);
			for (const AActor* Actor : P.Value)
			{
				FString Group;
				if (bEnvClass)
				{
					Group = P.Key;
				}
				else
				{
					FString Label = Actor->GetActorNameOrLabel();
					while (Label.Len() > 0 && (FChar::IsDigit(Label[Label.Len() - 1]) || Label[Label.Len() - 1] == TEXT('_')))
					{
						Label.LeftChopInline(1);
					}
					if (!IsEnvName(Label)) { continue; }
					Group = FString::Printf(TEXT("%s (%s)"), *Label, *P.Key);
				}
				EnvGroups.FindOrAdd(Group)++;
			}
		}
		EnvGroups.ValueSort([](int32 A, int32 B) { return A > B; });
		TArray<FString> EnvParts;
		for (const TPair<FString, int32>& P : EnvGroups)
		{
			if (EnvParts.Num() >= 16) { break; }
			EnvParts.Add(P.Value > 1 ? FString::Printf(TEXT("%s x%d"), *P.Key, P.Value) : P.Key);
		}
		const FString EnvLine = EnvParts.Num() > 0
			? FString::Printf(TEXT("\nLighting & environment: %s"), *FString::Join(EnvParts, TEXT(", ")))
			: FString();

		ClassCounts.ValueSort([](int32 A, int32 B) { return A > B; });
		TArray<FString> CountLines;
		for (const TPair<FString, int32>& P : ClassCounts)
		{
			CountLines.Add(FString::Printf(TEXT("%s x%d"), *P.Key, P.Value));
		}
		// Full per-class counts are always reported; per-actor entities are capped (design §12 Q7).
		const FString WpNote = External > 0
			? FString::Printf(TEXT(" (World Partition: %d external actors resolved)"), External) : FString();
		const FString CapNote = Total > MaxActorEntitiesPerLevel
			? FString::Printf(TEXT(" (%d listed as entities, round-robin by class — every class represented; all counted below)"), MaxActorEntitiesPerLevel)
			: FString();
		// Machine-readable skip accounting — doctor() reads this so an HLOD-heavy WP map stops
		// presenting as a silent 75-of-141 indexing shortfall (issue #15).
		const FString InfraNote = SkippedInfra > 0
			? FString::Printf(TEXT(" (%d infra actors counted, not indexed: HLOD/minimap)"), SkippedInfra)
			: FString();
		AddSummary(O, Id, FString::Printf(TEXT("%s (Level)\nActors: %d in %d classes%s%s%s%s\n%s"),
			*Name, Total, ClassCounts.Num(), *WpNote, *CapNote, *InfraNote, *EnvLine, *FString::Join(CountLines, TEXT(", "))));
	}

	/**
	 * Level Sequence recipe (issue #34): bindings (possessable/spawnable + class), every skeletal
	 * animation and audio section with its start/end time as typed `plays-anim` / `plays-audio`
	 * edges (attrs.sections lists binding + seconds for each use), sub-sequences as
	 * `plays-sequence`, and camera cuts. A timeline chunk ("4.9-7.2s REX: A_Talk_02") answers "who is
	 * on screen at 14 s"; References(anim, "in", edgeType="plays-anim") answers "which sequences
	 * play this animation".
	 */
	void RecipeLevelSequence(FOut& O, const ULevelSequence* Seq, const FString& Id, const FString& Name)
	{
		UMovieScene* MS = Seq->GetMovieScene();
		if (!MS)
		{
			AddSummary(O, Id, FString::Printf(TEXT("%s (LevelSequence)\nno movie scene"), *Name));
			return;
		}
		const FFrameRate Tick = MS->GetTickResolution();
		const TRange<FFrameNumber> Playback = MS->GetPlaybackRange();
		const double PlayStart = Playback.GetLowerBound().IsClosed() ? Tick.AsSeconds(FFrameTime(Playback.GetLowerBoundValue())) : 0.0;
		const double PlayEnd = Playback.GetUpperBound().IsClosed() ? Tick.AsSeconds(FFrameTime(Playback.GetUpperBoundValue())) : PlayStart;
		auto SectionSeconds = [&](const UMovieSceneSection* S, double& OutStart, double& OutEnd)
		{
			OutStart = S->HasStartFrame() ? Tick.AsSeconds(FFrameTime(S->GetInclusiveStartFrame())) : PlayStart;
			OutEnd = S->HasEndFrame() ? Tick.AsSeconds(FFrameTime(S->GetExclusiveEndFrame())) : PlayEnd;
		};

		// Binding guid -> display name + class.
		TMap<FGuid, FString> BindingNames;
		TArray<FString> BindingLines;
		for (int32 i = 0; i < MS->GetPossessableCount(); ++i)
		{
			const FMovieScenePossessable& P = MS->GetPossessable(i);
			FString Class;
#if WITH_EDITORONLY_DATA
			if (const UClass* C = P.GetPossessedObjectClass()) { Class = C->GetName(); }
#endif
			BindingNames.Add(P.GetGuid(), P.GetName());
			BindingLines.Add(Class.IsEmpty() ? P.GetName() : FString::Printf(TEXT("%s [%s]"), *P.GetName(), *Class));
		}
		for (int32 i = 0; i < MS->GetSpawnableCount(); ++i)
		{
			const FMovieSceneSpawnable& S = MS->GetSpawnable(i);
			const UObject* Template = S.GetObjectTemplate();
			BindingNames.Add(S.GetGuid(), S.GetName());
			BindingLines.Add(FString::Printf(TEXT("%s [%s, spawnable]"), *S.GetName(),
				Template ? *Template->GetClass()->GetName() : TEXT("?")));
		}
		// Component bindings (a character's "Body" mesh) carry the animation tracks: name them
		// "Actor.Component" so the timeline says WHO plays the clip, not just "Body".
		{
			TMap<FGuid, FString> Qualified;
			for (int32 i = 0; i < MS->GetPossessableCount(); ++i)
			{
				const FMovieScenePossessable& P = MS->GetPossessable(i);
				if (const FString* ParentName = P.GetParent().IsValid() ? BindingNames.Find(P.GetParent()) : nullptr)
				{
					Qualified.Add(P.GetGuid(), *ParentName + TEXT(".") + P.GetName());
				}
			}
			for (const TPair<FGuid, FString>& Q : Qualified) { BindingNames.Add(Q.Key, Q.Value); }
		}

		struct FPlay { FString Type; FString Dst; FString AssetName; TArray<TSharedPtr<FJsonValue>> Sections; TArray<FString> Bindings; };
		TMap<FString, FPlay> Plays;
		struct FTimelineRow { double Start; double End; FString Text; };
		TArray<FTimelineRow> Timeline;
		auto AddPlay = [&](const TCHAR* Type, const UObject* Asset, const FString& Binding, const UMovieSceneSection* S)
		{
			if (!Asset || !IsProjectObject(Asset)) { return; }
			double Start = 0.0, End = 0.0;
			SectionSeconds(S, Start, End);
			const FString Dst = AssetIdOf(Asset);
			FPlay& P = Plays.FindOrAdd(FString(Type) + TEXT("|") + Dst);
			P.Type = Type; P.Dst = Dst; P.AssetName = Asset->GetName();
			P.Bindings.AddUnique(Binding);
			TSharedRef<FJsonObject> SectionJson = MakeShared<FJsonObject>();
			SectionJson->SetStringField(TEXT("binding"), Binding);
			SectionJson->SetNumberField(TEXT("startSeconds"), FMath::RoundToDouble(Start * 1000.0) / 1000.0);
			SectionJson->SetNumberField(TEXT("endSeconds"), FMath::RoundToDouble(End * 1000.0) / 1000.0);
			P.Sections.Add(MakeShared<FJsonValueObject>(SectionJson));
			Timeline.Add({ Start, End, FString::Printf(TEXT("%s: %s %s"), *Binding,
				FCString::Strcmp(Type, TEXT("plays-anim")) == 0 ? TEXT("anim") : (FCString::Strcmp(Type, TEXT("plays-audio")) == 0 ? TEXT("audio") : TEXT("sequence")),
				*Asset->GetName()) });
		};
		auto ScanTracks = [&](const TArray<UMovieSceneTrack*>& Tracks, const FString& Binding)
		{
			for (const UMovieSceneTrack* Track : Tracks)
			{
				if (!Track) { continue; }
				for (const UMovieSceneSection* S : Track->GetAllSections())
				{
					if (!S) { continue; }
					if (const UMovieSceneSkeletalAnimationSection* Anim = Cast<UMovieSceneSkeletalAnimationSection>(S))
					{
						AddPlay(TEXT("plays-anim"), Anim->Params.Animation, Binding, S);
					}
					else if (const UMovieSceneAudioSection* Audio = Cast<UMovieSceneAudioSection>(S))
					{
						AddPlay(TEXT("plays-audio"), Audio->GetSound(), Binding, S);
					}
					else if (const UMovieSceneSubSection* Sub = Cast<UMovieSceneSubSection>(S))
					{
						AddPlay(TEXT("plays-sequence"), Sub->GetSequence(), Binding, S);
					}
				}
			}
		};
		const UMovieScene* ConstMS = MS;
		for (const FMovieSceneBinding& B : ConstMS->GetBindings())
		{
			const FString* Known = BindingNames.Find(B.GetObjectGuid());
			ScanTracks(B.GetTracks(), Known ? *Known : B.GetObjectGuid().ToString(EGuidFormats::Short));
		}
		ScanTracks(MS->GetTracks(), TEXT("(sequence)")); // root audio/sub-sequence tracks

		// Camera cuts.
		TArray<FString> CutLines;
		if (const UMovieSceneCameraCutTrack* CutTrack = Cast<UMovieSceneCameraCutTrack>(MS->GetCameraCutTrack()))
		{
			for (const UMovieSceneSection* S : CutTrack->GetAllSections())
			{
				const UMovieSceneCameraCutSection* Cut = Cast<UMovieSceneCameraCutSection>(S);
				if (!Cut) { continue; }
				double Start = 0.0, End = 0.0;
				SectionSeconds(Cut, Start, End);
				const FString* Camera = BindingNames.Find(Cut->GetCameraBindingID().GetGuid());
				const FString CameraName = Camera ? *Camera : TEXT("?");
				CutLines.Add(FString::Printf(TEXT("%.1f-%.1fs %s"), Start, End, *CameraName));
				Timeline.Add({ Start, End, FString::Printf(TEXT("camera cut: %s"), *CameraName) });
			}
		}

		TArray<FString> AnimLines, AudioLines, SubLines;
		for (TPair<FString, FPlay>& Pair : Plays)
		{
			FPlay& P = Pair.Value;
			TSharedRef<FJsonObject> Edge = GameIQ::MakeEdge(Id, P.Dst, P.Type, FString::Join(P.Bindings, TEXT(", ")));
			TSharedRef<FJsonObject> Attrs = MakeShared<FJsonObject>();
			Attrs->SetStringField(TEXT("via"), FString::Join(P.Bindings, TEXT(", ")));
			Attrs->SetArrayField(TEXT("sections"), P.Sections);
			Edge->SetObjectField(TEXT("attrs"), Attrs);
			O.Edges.Add(MakeShared<FJsonValueObject>(Edge));
			const FString Line = FString::Printf(TEXT("%s (%s, %d section%s)"), *P.AssetName,
				*FString::Join(P.Bindings, TEXT(", ")), P.Sections.Num(), P.Sections.Num() == 1 ? TEXT("") : TEXT("s"));
			(P.Type == TEXT("plays-anim") ? AnimLines : (P.Type == TEXT("plays-audio") ? AudioLines : SubLines)).Add(Line);
		}
		AnimLines.Sort(); AudioLines.Sort(); SubLines.Sort();

		const FFrameRate Display = MS->GetDisplayRate();
		FString Summary = FString::Printf(TEXT("%s (LevelSequence)\nLength: %.2fs at %.0f fps, Bindings: %d, Camera cuts: %d"),
			*Name, PlayEnd - PlayStart, Display.AsDecimal(), BindingLines.Num(), CutLines.Num());
		if (BindingLines.Num() > 0) { Summary += TEXT("\nBindings: ") + FString::Join(BindingLines, TEXT(", ")); }
		if (CutLines.Num() > 0) { Summary += TEXT("\nCamera cuts: ") + FString::Join(CutLines, TEXT(", ")); }
		if (AnimLines.Num() > 0) { Summary += TEXT("\nAnimations: ") + FString::Join(AnimLines, TEXT(", ")); }
		if (AudioLines.Num() > 0) { Summary += TEXT("\nAudio: ") + FString::Join(AudioLines, TEXT(", ")); }
		if (SubLines.Num() > 0) { Summary += TEXT("\nSub-sequences: ") + FString::Join(SubLines, TEXT(", ")); }
		AddSummary(O, Id, Summary.Left(8000));

		if (Timeline.Num() > 0)
		{
			Timeline.StableSort([](const FTimelineRow& A, const FTimelineRow& B) { return A.Start < B.Start; });
			TArray<FString> Rows;
			for (const FTimelineRow& R : Timeline)
			{
				Rows.Add(FString::Printf(TEXT("%.2f-%.2fs %s"), R.Start, R.End, *R.Text));
			}
			O.Chunks.Add(MakeShared<FJsonValueObject>(GameIQ::MakeChunk(
				FString::Printf(TEXT("%s#timeline"), *Id), Id, TEXT("sequence-timeline"),
				FString::Printf(TEXT("%s timeline\n%s"), *Name, *FString::Join(Rows, TEXT("\n"))).Left(8000))));
		}
	}

	/** Asset classes whose bespoke recipe needs the UObject loaded. Everything else goes through
	 *  the no-load tag path. (A custom C++ subclass of one of these registers under its own class
	 *  name and falls to the tag path — Tier 0 still covers it fully.) */
	bool ClassNeedsLoad(const FString& AssetClassName)
	{
		static const TSet<FString> LoadClasses = {
			TEXT("StaticMesh"), TEXT("SkeletalMesh"), TEXT("Skeleton"), TEXT("DataTable"),
			TEXT("Material"), TEXT("MaterialInstanceConstant"),
			TEXT("InputMappingContext"), TEXT("InputAction"), TEXT("World"), TEXT("LevelSequence") };
		return LoadClasses.Contains(AssetClassName);
	}
}

void GameIQAsset::ExtractAsset(
	UObject* Asset,
	TArray<TSharedPtr<FJsonValue>>& Entities,
	TArray<TSharedPtr<FJsonValue>>& Edges,
	TArray<TSharedPtr<FJsonValue>>& Chunks,
	const FAssetData* RegistryData,
	bool bIncludeExternalActors)
{
	if (!Asset || !IsProjectObject(Asset)) { return; }
	FOut O{ Entities, Edges, Chunks };
	const FString Id = AssetIdOf(Asset);
	const FString Name = Asset->GetName();

	if (const UStaticMesh* SM = Cast<UStaticMesh>(Asset)) { RecipeStaticMesh(O, SM, Id, Name, RegistryData); }
	else if (const USkeletalMesh* SK = Cast<USkeletalMesh>(Asset)) { RecipeSkeletalMesh(O, SK, Id, Name); }
	else if (const UTexture2D* Tex = Cast<UTexture2D>(Asset)) { RecipeTexture(O, Tex, Id, Name); }
	else if (const USkeleton* Skel = Cast<USkeleton>(Asset)) { RecipeSkeleton(O, Skel, Id, Name); }
	else if (const UDataTable* DT = Cast<UDataTable>(Asset)) { RecipeDataTable(O, DT, Id, Name); }
	else if (const UMaterialInterface* Mat = Cast<UMaterialInterface>(Asset)) { RecipeMaterial(O, Mat, Id, Name); }
	else if (const UInputMappingContext* IMC = Cast<UInputMappingContext>(Asset)) { RecipeInputMappingContext(O, IMC, Id, Name); }
	else if (const UInputAction* IA = Cast<UInputAction>(Asset)) { RecipeInputAction(O, IA, Id, Name); }
	else if (UWorld* World = Cast<UWorld>(Asset)) { RecipeLevel(O, World, Id, Name, bIncludeExternalActors); }
	else if (const ULevelSequence* Seq = Cast<ULevelSequence>(Asset)) { RecipeLevelSequence(O, Seq, Id, Name); }
	else
	{
		const FString Props = GenericReflectionSummary(O, Asset, Id);
		const FString ClassName = Asset->GetClass()->GetName();
		AddSummary(O, Id, Props.IsEmpty()
			? FString::Printf(TEXT("%s (%s)"), *Name, *ClassName)
			: FString::Printf(TEXT("%s (%s)\n%s"), *Name, *ClassName, *Props));
	}
}

void GameIQAsset::ExtractFromRegistryTags(
	const FAssetData& Data,
	TArray<TSharedPtr<FJsonValue>>& Entities,
	TArray<TSharedPtr<FJsonValue>>& Edges,
	TArray<TSharedPtr<FJsonValue>>& Chunks)
{
	FOut O{ Entities, Edges, Chunks };
	const FString Id = GameIQHash::AssetIdOfPackage(Data.PackageName);
	const FString Name = Data.AssetName.ToString();
	if (Data.AssetClassPath.GetAssetName() == FName(TEXT("Texture2D")) && ExtractTextureNoLoad(O, Data, Id, Name)) { return; }
	ExtractFromTags(O, Data, Id, Name);
}

UGameIQAssetsCommandlet::UGameIQAssetsCommandlet()
{
	IsClient = false;
	IsServer = false;
	IsEditor = true;
	LogToConsole = true;
	ShowErrorCount = false; // benign engine load warnings shouldn't inflate the error count
}

int32 UGameIQAssetsCommandlet::Main(const FString& Params)
{
	FString OutDir;
	if (!FParse::Value(*Params, TEXT("out="), OutDir))
	{
		OutDir = FPaths::Combine(FPaths::ProjectDir(), TEXT(".gameiq"), TEXT("extract"));
	}
	IFileManager::Get().MakeDirectory(*OutDir, /*Tree=*/true);

	const FString ProjectRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	const TArray<FString> ShallowPaths = GameIQWalk::LoadShallowPackagePaths(ProjectRoot);
	if (ShallowPaths.Num() > 0)
	{
		UE_LOG(LogGameIQAssets, Display, TEXT("Game IQ assets: %d shallow content path(s) — tag-only extraction, no loads under: %s"),
			ShallowPaths.Num(), *FString::Join(ShallowPaths, TEXT(", ")));
	}

	// Incremental rebuild (-full forces a from-scratch pass, ignoring/overwriting the cache).
	// The cache is keyed to the index DB's generation: if the DB was rebuilt (self-heal, deleted),
	// "unchanged" would mean "carried forward into a DB that doesn't hold the rows" — invalid.
	const bool bForceFull = FParse::Param(*Params, TEXT("full"));
	FString DbGeneration = FGameIQStore::ReadMetaValue(TEXT("dbGeneration"));
	if (DbGeneration.IsEmpty())
	{
		// No index DB yet (or no generation stamp): create it now so the signature cache written at
		// the end of this run is keyed to a real generation and the NEXT run can be incremental.
		// (GameIQBuild pre-creates the DB before launching stages; this covers standalone runs.)
		FGameIQStore Store;
		if (Store.Open())
		{
			DbGeneration = Store.GetMeta(TEXT("dbGeneration"));
			Store.Close();
		}
	}
	const FString HashCachePath = FPaths::Combine(OutDir, TEXT("asset-hashes.json"));
	TMap<FString, FString> PrevSigs = (bForceFull || DbGeneration.IsEmpty())
		? TMap<FString, FString>()
		: GameIQHash::LoadSignatureCache(HashCachePath, DbGeneration);
	const bool bDeltaMode = PrevSigs.Num() > 0;
	TMap<FString, FString> NewSigs;
	NewSigs.Reserve(PrevSigs.Num());

	FAssetRegistryModule& ARM =
		FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	IAssetRegistry& AR = ARM.Get();
	AR.SearchAllAssets(/*bSynchronous=*/true);

	FARFilter Filter;
	Filter.PackagePaths.Add(FName(TEXT("/Game")));
	Filter.bRecursivePaths = true;
	TArray<FAssetData> Assets;
	AR.GetAssets(Filter, Assets);

	TArray<TSharedPtr<FJsonValue>> Entities;
	TArray<TSharedPtr<FJsonValue>> Edges;
	TArray<TSharedPtr<FJsonValue>> Chunks;
	TArray<FString> Replaces;    // delta mode: changed + removed subtree roots
	TSet<FString> SeenIds;       // to compute removals against the previous cache

	const int32 TotalAssets = Assets.Num();
	int32 Considered = 0;
	int32 Loaded = 0;
	int32 TagOnly = 0;
	int32 Skipped = 0;
	int32 Index = 0;
	int32 LoadedSinceLastGC = 0;
	double LastProgressLogTime = FPlatformTime::Seconds();

	// GC policy: a full purge costs O(entire live UObject graph), so run it on memory pressure
	// (checked every 64 loads) with a hard backstop every 1000 loads — not on a fixed small
	// interval that mostly measures GC, and never for tag-only assets (nothing was loaded).
	auto MaybeCollectGarbage = [&LoadedSinceLastGC]()
	{
		if (++LoadedSinceLastGC >= 1000)
		{
			CollectGarbage(RF_NoFlags, /*bPerformFullPurge=*/true);
			LoadedSinceLastGC = 0;
			return;
		}
		if ((LoadedSinceLastGC & 63) == 0)
		{
			const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();
			if (Stats.UsedPhysical > Stats.TotalPhysical / 10 * 7)
			{
				CollectGarbage(RF_NoFlags, /*bPerformFullPurge=*/true);
				LoadedSinceLastGC = 0;
			}
		}
	};

	for (const FAssetData& Data : Assets)
	{
		++Index;
		const double Now = FPlatformTime::Seconds();
		if (Now - LastProgressLogTime >= 2.0)
		{
			UE_LOG(LogGameIQAssets, Display, TEXT("Game IQ assets: %d/%d scanned (%d loaded, %d tag-only, %d skipped-unchanged so far)..."),
				Index, TotalAssets, Loaded, TagOnly, Skipped);
			LastProgressLogTime = Now;
		}

		// Blueprints are handled by the GameIQBlueprints (Tier 2) commandlet.
		if (Data.AssetClassPath.GetAssetName().ToString().EndsWith(TEXT("Blueprint"))) { continue; }

		// World Partition external actors (One-File-Per-Actor) are resolved by RecipeLevel into typed,
		// level-linked actor entities — skip them here so they aren't also emitted as orphaned generic
		// assets (which surfaced only misleading top-level property diffs, no light detail).
		const FString PackageName = Data.PackageName.ToString();
		if (PackageName.Contains(TEXT("/__ExternalActors__/"))) { continue; }

		const FString Id = GameIQHash::AssetIdOfPackage(Data.PackageName);
		const FString Sig = GameIQHash::ComputeChangeSignature(AR, Data);
		SeenIds.Add(Id);
		++Considered;

		// Incremental rebuild: an unchanged asset's rows already live in the index — skip it
		// entirely (it is neither re-extracted nor re-serialized). An empty Sig means "unknown"
		// and is never cached or matched, so an asset Game IQ can't confidently fingerprint is
		// always reprocessed.
		if (bDeltaMode && !Sig.IsEmpty())
		{
			if (const FString* Prev = PrevSigs.Find(Id))
			{
				if (*Prev == Sig)
				{
					NewSigs.Add(Id, Sig);
					++Skipped;
					continue;
				}
			}
		}

		FOut O{ Entities, Edges, Chunks };
		const FString AssetName = Data.AssetName.ToString();
		const FString ClassName = Data.AssetClassPath.GetAssetName().ToString();

		bool bHandled = false;
		// Texture2D: dimensions come from the registry's `Dimensions` tag — no load.
		if (ClassName == TEXT("Texture2D"))
		{
			bHandled = ExtractTextureNoLoad(O, Data, Id, AssetName);
			if (bHandled) { ++TagOnly; }
		}
		// Shallow content and every class without a bespoke recipe: tag-based summary, no load.
		if (!bHandled && (GameIQWalk::IsShallowPackage(PackageName, ShallowPaths) || !ClassNeedsLoad(ClassName)))
		{
			ExtractFromTags(O, Data, Id, AssetName);
			bHandled = true;
			++TagOnly;
		}

		if (!bHandled)
		{
			UObject* Asset = Data.GetAsset();
			if (!Asset || !IsProjectObject(Asset)) { continue; }
			GameIQAsset::ExtractAsset(Asset, Entities, Edges, Chunks, &Data);
			++Loaded;
			MaybeCollectGarbage();
		}

		if (bDeltaMode) { Replaces.Add(Id); }
		if (!Sig.IsEmpty()) { NewSigs.Add(Id, Sig); }
	}

	// Assets that existed last run but are gone now: their producer-owned rows must be dropped.
	if (bDeltaMode)
	{
		for (const TPair<FString, FString>& Prev : PrevSigs)
		{
			if (!SeenIds.Contains(Prev.Key)) { Replaces.Add(Prev.Key); }
		}
	}

	GameIQHash::SaveSignatureCache(HashCachePath, NewSigs, DbGeneration);
	const double HitRate = Considered > 0 ? 100.0 * Skipped / Considered : 0.0;
	UE_LOG(LogGameIQAssets, Display, TEXT("Game IQ assets: %d considered — %d loaded, %d tag-only, %d skipped-unchanged (%.0f%% cache hits)."),
		Considered, Loaded, TagOnly, Skipped, HitRate);

	if (!GameIQ::WriteOutput(OutDir, TEXT("assets.json"), AssetsProducer, Entities, Edges, Chunks,
		bDeltaMode ? &Replaces : nullptr))
	{
		UE_LOG(LogGameIQAssets, Error, TEXT("Failed to write assets.json to %s"), *OutDir);
		return 1;
	}

	UE_LOG(LogGameIQAssets, Display,
		TEXT("Game IQ: wrote %s assets.json — %d entities, %d edges, %d chunks%s"),
		bDeltaMode ? TEXT("delta") : TEXT("full"), Entities.Num(), Edges.Num(), Chunks.Num(),
		bDeltaMode ? *FString::Printf(TEXT(" (%d replaced roots)"), Replaces.Num()) : TEXT(""));
	return 0;
}
