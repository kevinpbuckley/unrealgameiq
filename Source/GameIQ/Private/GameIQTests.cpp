// Copyright Buckley Builds LLC. All Rights Reserved.

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "GameIQActorMaterials.h"
#include "Materials/MaterialInstanceConstant.h"
#include "GameIQCppParse.h"
#include "GameIQDocText.h"
#include "GameIQFileWalk.h"
#include "GameIQGit.h"
#include "GameIQPaths.h"
#include "GameIQProjectChecks.h"
#include "GameIQQuery.h"
#include "GameIQSnapshots.h"
#include "Misc/FileHelper.h"
#include "GameIQStore.h"
#include "GameIQTextUtil.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "SQLiteDatabase.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace GameIQTestUtil
{
	FString TempDbPath(const TCHAR* Name)
	{
		const FString Dir = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("GameIQTests"));
		IFileManager::Get().MakeDirectory(*Dir, /*Tree=*/true);
		const FString Path = FPaths::Combine(Dir, Name);
		IFileManager::Get().Delete(*Path, false, true, true);
		IFileManager::Get().Delete(*(Path + TEXT("-wal")), false, true, true);
		IFileManager::Get().Delete(*(Path + TEXT("-shm")), false, true, true);
		return Path;
	}

	TSharedPtr<FJsonValue> Entity(const TCHAR* Id, const TCHAR* Kind, const TCHAR* Name, const TCHAR* Parent = nullptr,
		const TCHAR* Path = TEXT("/Game/Test"))
	{
		TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetStringField(TEXT("id"), Id);
		O->SetStringField(TEXT("kind"), Kind);
		O->SetStringField(TEXT("name"), Name);
		O->SetStringField(TEXT("path"), Path);
		O->SetStringField(TEXT("source"), TEXT("asset"));
		if (Parent) { O->SetStringField(TEXT("parent"), Parent); }
		return MakeShared<FJsonValueObject>(O);
	}

	TSharedPtr<FJsonValue> Edge(const TCHAR* Src, const TCHAR* Dst, const TCHAR* Type)
	{
		TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetStringField(TEXT("src"), Src);
		O->SetStringField(TEXT("dst"), Dst);
		O->SetStringField(TEXT("type"), Type);
		return MakeShared<FJsonValueObject>(O);
	}

	TSharedPtr<FJsonValue> Chunk(const TCHAR* Id, const TCHAR* EntityId, const TCHAR* Text)
	{
		TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetStringField(TEXT("id"), Id);
		O->SetStringField(TEXT("entityId"), EntityId);
		O->SetStringField(TEXT("kind"), TEXT("recipe-summary"));
		O->SetStringField(TEXT("text"), Text);
		return MakeShared<FJsonValueObject>(O);
	}

	int64 CountRows(const FString& DbPath, const TCHAR* Sql)
	{
		FSQLiteDatabase Db;
		if (!Db.Open(*DbPath, ESQLiteDatabaseOpenMode::ReadOnly)) { return -1; }
		int64 N = -1;
		{
			FSQLitePreparedStatement Stmt(Db, Sql);
			if (Stmt.IsValid() && Stmt.Step() == ESQLitePreparedStatementStepResult::Row)
			{
				Stmt.GetColumnValueByIndex(0, N);
			}
		}
		Db.Close();
		return N;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQHtmlDocParseTest, "GameIQ.Docs.HtmlParsing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FGameIQHtmlDocParseTest::RunTest(const FString& Parameters)
{
	const FString Html = TEXT("<!doctype html><html><head><title>Combat &amp; Abilities</title>")
		TEXT("<style>.hidden{display:none}</style><script>ignoreMe()</script></head><body>")
		TEXT("<section><h2>Damage Model</h2><p>Armor reduces damage.</p></section>")
		TEXT("<h3>Status Effects</h3><ul><li>Burn</li><li>Freeze</li></ul></body></html>");
	const GameIQDocText::FParsed Parsed = GameIQDocText::Parse(Html, TEXT("html"));

	TestTrue(TEXT("HTML is supported"), Parsed.bSupported);
	TestEqual(TEXT("format is HTML"), Parsed.Format, FString(TEXT("html")));
	TestEqual(TEXT("title falls back to the HTML title element"), Parsed.Title, FString(TEXT("Combat & Abilities")));
	TestEqual(TEXT("headings create sections"), Parsed.Sections.Num(), 2);
	if (Parsed.Sections.Num() == 2)
	{
		TestEqual(TEXT("H2 heading is retained"), Parsed.Sections[0].Heading, FString(TEXT("Damage Model")));
		TestTrue(TEXT("paragraph text is searchable"), Parsed.Sections[0].Body.Contains(TEXT("Armor reduces damage.")));
		TestEqual(TEXT("H3 heading is retained"), Parsed.Sections[1].Heading, FString(TEXT("Status Effects")));
		TestTrue(TEXT("list text is searchable"), Parsed.Sections[1].Body.Contains(TEXT("Burn")) && Parsed.Sections[1].Body.Contains(TEXT("Freeze")));
	}
	const FString CombinedText = GameIQDocText::HtmlToText(Html);
	TestFalse(TEXT("scripts are omitted"), CombinedText.Contains(TEXT("ignoreMe")));
	TestFalse(TEXT("styles are omitted"), CombinedText.Contains(TEXT("display:none")));
	return true;
}

/**
 * Fresh-DB schema creation. This is the regression test for the July 2026 empty-index bug:
 * FSQLiteDatabase::Execute runs only the FIRST statement of a multi-statement string, so the
 * old multi-statement migration created just `meta`, stamped user_version anyway, and every
 * insert/query silently failed. Verifies every table (incl. FTS) really exists on a new file.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQStoreSchemaTest, "GameIQ.Store.SchemaCreation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQStoreSchemaTest::RunTest(const FString& Parameters)
{
	const FString DbPath = GameIQTestUtil::TempDbPath(TEXT("schema.db"));

	FGameIQStore Store;
	TestTrue(TEXT("fresh DB opens"), Store.OpenAtPath(DbPath));
	TestFalse(TEXT("dbGeneration stamped"), Store.GetMeta(TEXT("dbGeneration")).IsEmpty());
	Store.Close();

	for (const TCHAR* Table : { TEXT("meta"), TEXT("entities"), TEXT("edges"), TEXT("chunks"), TEXT("chunks_fts") })
	{
		const FString Sql = FString::Printf(TEXT("SELECT COUNT(*) FROM sqlite_master WHERE name = '%s'"), Table);
		TestEqual(FString::Printf(TEXT("table %s exists"), Table), GameIQTestUtil::CountRows(DbPath, *Sql), (int64)1);
	}

	// Re-open is idempotent (schema already valid, no self-heal churn) and the generation persists.
	FGameIQStore Store2;
	TestTrue(TEXT("re-open succeeds"), Store2.OpenAtPath(DbPath));
	const FString Gen = Store2.GetMeta(TEXT("dbGeneration"));
	Store2.Close();
	TestFalse(TEXT("generation stable across reopen"), Gen.IsEmpty());
	return true;
}

/** Ingest round-trip: rows land, producer replace doesn't duplicate, FTS triggers stay in sync
 *  and porter stemming matches inflected query terms. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQStoreIngestTest, "GameIQ.Store.IngestRoundtrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQStoreIngestTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("ingest.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }

	const TArray<TSharedPtr<FJsonValue>> Entities = {
		Entity(TEXT("asset:/Game/Test/BP_PlayerCharacter"), TEXT("blueprint"), TEXT("BP_PlayerCharacter")),
		Entity(TEXT("asset:/Game/Test/BP_PlayerCharacter::var::Health"), TEXT("bp-variable"), TEXT("Health"), TEXT("asset:/Game/Test/BP_PlayerCharacter")),
	};
	const TArray<TSharedPtr<FJsonValue>> Edges = {
		Edge(TEXT("asset:/Game/Test/BP_PlayerCharacter"), TEXT("cpp:Character"), TEXT("inherits")),
	};
	const TArray<TSharedPtr<FJsonValue>> Chunks = {
		Chunk(TEXT("c1"), TEXT("asset:/Game/Test/BP_PlayerCharacter"), TEXT("BP_PlayerCharacter handles reloading the weapon")),
		Chunk(TEXT("c2"), TEXT("asset:/Game/Test/BP_PlayerCharacter::var::Health"), TEXT("float Health = 100")),
	};
	TestTrue(TEXT("ingest succeeds"), Store.IngestProducer(TEXT("test-producer"), Entities, Edges, Chunks));

	int64 E = 0, Ed = 0, C = 0;
	Store.GetCounts(E, Ed, C);
	TestEqual(TEXT("entities"), E, (int64)2);
	TestEqual(TEXT("edges"), Ed, (int64)1);
	TestEqual(TEXT("chunks"), C, (int64)2);

	// Re-ingesting the same producer replaces, not duplicates.
	TestTrue(TEXT("re-ingest succeeds"), Store.IngestProducer(TEXT("test-producer"), Entities, Edges, Chunks));
	Store.GetCounts(E, Ed, C);
	TestEqual(TEXT("entities unchanged after re-ingest"), E, (int64)2);
	TestEqual(TEXT("chunks unchanged after re-ingest"), C, (int64)2);
	Store.Close();

	// FTS triggers: index tracks the chunks table 1:1.
	TestEqual(TEXT("fts rows"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM chunks_fts")), (int64)2);
	// Porter stemming: "reload" matches "reloading".
	TestEqual(TEXT("stemmed match"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM chunks_fts WHERE chunks_fts MATCH '\"reload\"'")), (int64)1);
	// Aux tokens: "player" matches BP_PlayerCharacter via camel/underscore splitting — both chunks,
	// because the variable chunk's entity id also carries the owner's identifier.
	TestEqual(TEXT("aux identifier match"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM chunks_fts WHERE chunks_fts MATCH '\"player\"'")), (int64)2);
	return true;
}

/** Producer-scoped delta: replacing one producer's subtree rows must leave other producers'
 *  rows on the same entities untouched (registry root entity survives an assets delta). */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQStorePatchTest, "GameIQ.Store.ProducerScopedPatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQStorePatchTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("patch.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }

	// Registry owns the root entity + a depends-on edge; assets owns a chunk + a child entity.
	Store.IngestProducer(TEXT("registry"),
		{ Entity(TEXT("asset:/Game/Test/Mesh"), TEXT("asset"), TEXT("Mesh")) },
		{ Edge(TEXT("asset:/Game/Test/Mesh"), TEXT("asset:/Game/Test/Mat"), TEXT("depends-on")) },
		{});
	Store.IngestProducer(TEXT("assets"),
		{ Entity(TEXT("asset:/Game/Test/Mesh::sub"), TEXT("level-actor"), TEXT("Sub"), TEXT("asset:/Game/Test/Mesh")) },
		{ Edge(TEXT("asset:/Game/Test/Mesh"), TEXT("asset:/Game/Test/Skel"), TEXT("uses-skeleton")) },
		{ Chunk(TEXT("mesh#summary"), TEXT("asset:/Game/Test/Mesh"), TEXT("old summary")) });

	// Assets delta replaces the Mesh subtree with a new chunk (no child this time).
	TestTrue(TEXT("delta patch succeeds"), Store.PatchProducerScoped(
		{ TEXT("asset:/Game/Test/Mesh") },
		{},
		{},
		{ Chunk(TEXT("mesh#summary"), TEXT("asset:/Game/Test/Mesh"), TEXT("new summary")) },
		TEXT("assets")));
	Store.Close();

	// Registry's rows survive; assets' old child + edge are gone; new chunk is in.
	TestEqual(TEXT("registry root entity survives"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM entities WHERE id = 'asset:/Game/Test/Mesh'")), (int64)1);
	TestEqual(TEXT("registry edge survives"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM edges WHERE type = 'depends-on'")), (int64)1);
	TestEqual(TEXT("assets child entity replaced away"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM entities WHERE id = 'asset:/Game/Test/Mesh::sub'")), (int64)0);
	TestEqual(TEXT("assets edge replaced away"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM edges WHERE type = 'uses-skeleton'")), (int64)0);
	TestEqual(TEXT("new chunk text"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM chunks WHERE text = 'new summary'")), (int64)1);

	// Full (non-scoped) patch with an empty delta drops the whole subtree — the delete path.
	FGameIQStore Store2;
	if (!TestTrue(TEXT("reopen"), Store2.OpenAtPath(DbPath))) { return false; }
	TestTrue(TEXT("delete patch succeeds"), Store2.Patch({ TEXT("asset:/Game/Test/Mesh") }, {}, {}, {}, TEXT("assets")));
	Store2.Close();
	TestEqual(TEXT("entity fully removed"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM entities WHERE id = 'asset:/Game/Test/Mesh'")), (int64)0);
	TestEqual(TEXT("no orphan chunks"), CountRows(DbPath,
		TEXT("SELECT COUNT(*) FROM chunks WHERE entity_id = 'asset:/Game/Test/Mesh'")), (int64)0);
	return true;
}

/** Text utilities: camel splitting, FTS query building, aux token generation. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQTextUtilTest, "GameIQ.Text.Utilities",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQTextUtilTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("SplitCamel basic"), GameIQText::SplitCamel(TEXT("DirectionalLight")), FString(TEXT("Directional Light")));
	TestEqual(TEXT("SplitCamel acronym run kept"), GameIQText::SplitCamel(TEXT("HUDWidget")), FString(TEXT("HUDWidget")));
	TestEqual(TEXT("SplitCamel plain word"), GameIQText::SplitCamel(TEXT("light")), FString(TEXT("light")));

	TestEqual(TEXT("AND query"), GameIQText::BuildFtsQuery(TEXT("reload logic"), TEXT("AND")),
		FString(TEXT("\"reload\" AND \"logic\"")));
	TestEqual(TEXT("OR query"), GameIQText::BuildFtsQuery(TEXT("reload logic"), TEXT("OR")),
		FString(TEXT("\"reload\" OR \"logic\"")));
	TestEqual(TEXT("prefix query"), GameIQText::BuildFtsQuery(TEXT("relo"), TEXT("OR"), true),
		FString(TEXT("\"relo\"*")));
	TestEqual(TEXT("metacharacters neutralized"), GameIQText::BuildFtsQuery(TEXT("a-b (c)"), TEXT("AND")),
		FString(TEXT("\"a\" AND \"b\" AND \"c\"")));
	TestTrue(TEXT("empty input"), GameIQText::BuildFtsQuery(TEXT("!!!"), TEXT("AND")).IsEmpty());

	const FString Aux = GameIQText::BuildAuxTokens(
		TEXT("asset:/Game/Test/BP_PlayerCharacter"), TEXT("BP_PlayerCharacter (Blueprint)"));
	TestTrue(TEXT("aux splits identifier"), Aux.Contains(TEXT("Player Character")));
	return true;
}

namespace GameIQTestUtil
{
	/** Parse a query-layer JSON response and return its "result" value (nullptr on failure). */
	TSharedPtr<FJsonValue> ParseResult(const FString& Json)
	{
		TSharedPtr<FJsonObject> Obj;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Json);
		if (!FJsonSerializer::Deserialize(Reader, Obj) || !Obj.IsValid()) { return nullptr; }
		return Obj->TryGetField(TEXT("result"));
	}

	FString HitEntityId(const TSharedPtr<FJsonValue>& Hit)
	{
		const TSharedPtr<FJsonObject>* O = nullptr;
		if (!Hit.IsValid() || !Hit->TryGetObject(O)) { return FString(); }
		const TSharedPtr<FJsonObject>* E = nullptr;
		if (!(*O)->TryGetObjectField(TEXT("entity"), E)) { return FString(); }
		return (*E)->GetStringField(TEXT("id"));
	}
}

/**
 * Kind-weighted ranking: a placed actor whose property dump repeats the query term must not
 * outrank a real asset/blueprint entity that matches it once. This is the regression test for
 * the "player controls" failure: Ultra_Dynamic_Weather's "Player Camera Location" dump used to
 * beat every input asset on raw bm25.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQQueryRankingTest, "GameIQ.Query.KindWeightedRanking",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQQueryRankingTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("ranking.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"),
		{
			Entity(TEXT("asset:/Game/Maps/L::actor::Weather"), TEXT("level-actor"), TEXT("Weather")),
			Entity(TEXT("asset:/Game/Input/IMC_Controls"), TEXT("asset"), TEXT("IMC_Controls")),
		},
		{},
		{
			// bm25 alone would rank the term-spamming actor dump first.
			Chunk(TEXT("a1"), TEXT("asset:/Game/Maps/L::actor::Weather"),
				TEXT("player camera location player camera rotation player weather player position")),
			Chunk(TEXT("a2"), TEXT("asset:/Game/Input/IMC_Controls"),
				TEXT("player input mapping context")),
		});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Search(TEXT("player"), FString(), 10, 0));
	const TArray<TSharedPtr<FJsonValue>>* Hits = nullptr;
	if (!TestTrue(TEXT("search returns array"), Result.IsValid() && Result->TryGetArray(Hits))) { return false; }
	if (!TestEqual(TEXT("both entities hit"), Hits->Num(), 2)) { return false; }
	TestEqual(TEXT("asset outranks level-actor dump"),
		HitEntityId((*Hits)[0]), FString(TEXT("asset:/Game/Input/IMC_Controls")));
	return true;
}

/** Explain seed diversity: one chatty entity kind must not fill every seed slot. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQQueryExplainDiversityTest, "GameIQ.Query.ExplainSeedDiversity",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQQueryExplainDiversityTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("diversity.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	TArray<TSharedPtr<FJsonValue>> Entities, Chunks;
	for (int32 i = 0; i < 10; ++i)
	{
		const FString Id = FString::Printf(TEXT("asset:/Game/Maps/L::actor::A%d"), i);
		Entities.Add(Entity(*Id, TEXT("level-actor"), *FString::Printf(TEXT("A%d"), i)));
		// Repeat the term so every actor outscores the blueprint on raw bm25.
		Chunks.Add(Chunk(*FString::Printf(TEXT("c%d"), i), *Id,
			TEXT("player camera player location player rotation")));
	}
	Entities.Add(Entity(TEXT("asset:/Game/BP_Hero"), TEXT("blueprint"), TEXT("BP_Hero")));
	Chunks.Add(Chunk(TEXT("hero"), TEXT("asset:/Game/BP_Hero"), TEXT("hero blueprint with player input")));
	Store.IngestProducer(TEXT("test"), Entities, {}, Chunks);
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Explain(TEXT("player")));
	const TSharedPtr<FJsonObject>* Payload = nullptr;
	if (!TestTrue(TEXT("explain returns object"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
	const TArray<TSharedPtr<FJsonValue>>* Seeds = nullptr;
	if (!TestTrue(TEXT("seeds array"), (*Payload)->TryGetArrayField(TEXT("seeds"), Seeds))) { return false; }

	bool bHasBlueprint = false;
	for (const TSharedPtr<FJsonValue>& S : *Seeds)
	{
		if (HitEntityId(S) == TEXT("asset:/Game/BP_Hero")) { bHasBlueprint = true; }
	}
	TestTrue(TEXT("blueprint seeded despite 10 stronger level-actor hits"), bHasBlueprint);
	return true;
}

/** .cpp parsing: definitions (incl. ctor init lists) yield bodies, call sites don't, and
 *  Enhanced Input BindAction wiring is extracted with property/trigger/handler intact. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQCppParseTest, "GameIQ.Cpp.BodyAndBindingParse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQCppParseTest::RunTest(const FString& Parameters)
{
	const FString Cpp = TEXT(R"cpp(
#include "MyCharacter.h"

AMyCharacter::AMyCharacter()
	: Super(FObjectInitializer::Get())
{
	PrimaryActorTick.bCanEverTick = true;
}

void AMyCharacter::BeginPlay()
{
	Super::BeginPlay();
	const bool B = bFlag ? AMyCharacter::StaticHelper(1) : false;
}

void AMyCharacter::SetupPlayerInputComponent(UInputComponent* PlayerInputComponent)
{
	if (UEnhancedInputComponent* Input = Cast<UEnhancedInputComponent>(PlayerInputComponent))
	{
		Input->BindAction(MovementAction, ETriggerEvent::Triggered, this, &AMyCharacter::Move);
		Input->BindAction(JumpAction, ETriggerEvent::Started, this, &AMyCharacter::Jump);
		Input->BindAction(JumpAction, ETriggerEvent::Completed, this, &AMyCharacter::StopJump);
	}
}

void AMyCharacter::Move(const FInputActionValue& Value)
{
	AddMovementInput(GetActorForwardVector(), Value.Get<float>());
}
)cpp");

	TSet<FString> Known;
	Known.Add(TEXT("AMyCharacter"));
	TArray<GameIQCpp::FCppBody> Bodies;
	TArray<GameIQCpp::FInputBindingSite> Bindings;
	GameIQCpp::ParseCppBodies(Cpp, Known, Bodies, Bindings);

	TArray<FString> Names;
	for (const GameIQCpp::FCppBody& B : Bodies) { Names.Add(B.Func); }
	TestTrue(TEXT("ctor body found (init list)"), Names.Contains(TEXT("AMyCharacter")));
	TestTrue(TEXT("BeginPlay body found"), Names.Contains(TEXT("BeginPlay")));
	TestTrue(TEXT("Move body found"), Names.Contains(TEXT("Move")));
	TestFalse(TEXT("ternary call site is not a definition"), Names.Contains(TEXT("StaticHelper")));
	TestEqual(TEXT("definition count"), Bodies.Num(), 4); // ctor, BeginPlay, SetupPlayerInputComponent, Move

	for (const GameIQCpp::FCppBody& B : Bodies)
	{
		if (B.Func == TEXT("Move"))
		{
			TestTrue(TEXT("body text captured"), B.Body.Contains(TEXT("AddMovementInput")));
		}
	}

	if (!TestEqual(TEXT("three bindings"), Bindings.Num(), 3)) { return false; }
	TestEqual(TEXT("bind prop"), Bindings[0].Prop, FString(TEXT("MovementAction")));
	TestEqual(TEXT("bind trigger"), Bindings[0].Trigger, FString(TEXT("Triggered")));
	TestEqual(TEXT("bind class"), Bindings[0].ClassName, FString(TEXT("AMyCharacter")));
	TestEqual(TEXT("bind handler"), Bindings[0].Handler, FString(TEXT("Move")));
	TestEqual(TEXT("completed pair kept as separate call site"), Bindings[2].Handler, FString(TEXT("StopJump")));
	return true;
}

/** Best-effort call extraction: the four unambiguous shapes resolve against indexed functions
 *  (incl. through the ancestor chain), and comments/strings/unknown receivers never produce
 *  callees. Also covers param capture in ParseCppBodies and param-type resolution. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQCppCallExtractTest, "GameIQ.Cpp.CallExtraction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQCppCallExtractTest::RunTest(const FString& Parameters)
{
	using namespace GameIQCpp;

	// ParseCppBodies captures the raw parameter list.
	{
		TSet<FString> Known;
		Known.Add(TEXT("AMyChar"));
		TArray<FCppBody> Bodies;
		TArray<FInputBindingSite> Bindings;
		ParseCppBodies(TEXT("void AMyChar::Foo(AWeapon* Weapon, int32 Count)\n{\n\tWeapon->Equip();\n}\n"),
			Known, Bodies, Bindings);
		if (!TestEqual(TEXT("one body"), Bodies.Num(), 1)) { return false; }
		TestEqual(TEXT("params captured"), Bodies[0].Params.TrimStartAndEnd(),
			FString(TEXT("AWeapon* Weapon, int32 Count")));
	}

	// ParseParamTypes: known types resolve (incl. template inner), defaults are stripped.
	{
		TSet<FString> KnownCanonical;
		KnownCanonical.Add(TEXT("Weapon"));
		TMap<FString, FString> Out;
		ParseParamTypes(TEXT("USceneComponent* InParent, AWeapon* Weapon, const FString& Name = TEXT(\"x\"), TArray<AWeapon*> Extra"),
			KnownCanonical, Out);
		TestEqual(TEXT("two resolvable params"), Out.Num(), 2);
		TestEqual(TEXT("pointer param"), Out.FindRef(TEXT("Weapon")), FString(TEXT("Weapon")));
		TestEqual(TEXT("template inner param"), Out.FindRef(TEXT("Extra")), FString(TEXT("Weapon")));
	}

	FCallResolver R;
	R.BaseOf.Add(TEXT("Character"), TEXT("BaseCharacter"));
	R.FunctionsOf.Add(TEXT("Character"), { TEXT("Equip"), TEXT("PickupWeapon"), TEXT("PlayEquipMontage") });
	R.FunctionsOf.Add(TEXT("BaseCharacter"), { TEXT("AttachWeaponToSocket") });
	R.FunctionsOf.Add(TEXT("Weapon"), { TEXT("Equip"), TEXT("Drop") });
	R.PropTypeOf.FindOrAdd(TEXT("Character")).Add(TEXT("EquippedWeapon"), TEXT("Weapon"));

	TMap<FString, FString> ParamTypes;
	ParamTypes.Add(TEXT("Weapon"), TEXT("Weapon"));

	const FString Body = TEXT(R"cpp({
	// PickupWeapon(in a comment) must not match
	const FString S = TEXT("Drop(in a string) must not match");
	PickupWeapon(OverlappingWeapon);                       // bare, own class
	AttachWeaponToSocket(EquippedWeapon, FName("Sock"));   // bare, inherited
	Super::AttachWeaponToSocket(nullptr, Name);            // Super::
	ACharacter::PlayEquipMontage(Name);                    // qualified
	this->Equip();                                         // this->
	EquippedWeapon->Drop();                                // UPROPERTY-typed receiver
	Weapon->Equip(GetMesh(), Name, this, this);            // parameter-typed receiver
	Other->Drop();                                         // unknown receiver: dropped
	GetOwner()->Equip();                                   // chained receiver: dropped
	UnknownFn(1);                                          // not indexed: dropped
})cpp");

	TSet<FString> Callees;
	ExtractCalls(Body, TEXT("Character"), ParamTypes, R, Callees);

	TestTrue(TEXT("bare own-class call"), Callees.Contains(TEXT("Character::PickupWeapon")));
	TestTrue(TEXT("bare inherited call resolves to declaring class"), Callees.Contains(TEXT("BaseCharacter::AttachWeaponToSocket")));
	TestTrue(TEXT("qualified call"), Callees.Contains(TEXT("Character::PlayEquipMontage")));
	TestTrue(TEXT("this-> call"), Callees.Contains(TEXT("Character::Equip")));
	TestTrue(TEXT("property-typed member call"), Callees.Contains(TEXT("Weapon::Drop")));
	TestTrue(TEXT("parameter-typed member call"), Callees.Contains(TEXT("Weapon::Equip")));
	TestEqual(TEXT("no comment/string/unknown-receiver callees"), Callees.Num(), 6);
	return true;
}

/**
 * Reference-weighted ranking: between two entities with identical text matches, the one the
 * project actually references (e.g. the IMC eleven hero blueprints bind) must outrank the one
 * nothing uses (the bird pawn's IMC).
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQQueryRefWeightTest, "GameIQ.Query.ReferenceWeightedRanking",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQQueryRefWeightTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("refweight.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	TArray<TSharedPtr<FJsonValue>> Edges;
	for (int32 i = 0; i < 8; ++i)
	{
		Edges.Add(Edge(*FString::Printf(TEXT("asset:/Game/Heroes/BP_Hero%d"), i),
			TEXT("asset:/Game/Input/IMC_Popular"), TEXT("binds-input")));
	}
	Store.IngestProducer(TEXT("test"),
		{
			// Insertion order favors the lonely one so the test fails without the boost.
			Entity(TEXT("asset:/Game/Input/IMC_Lonely"), TEXT("asset"), TEXT("IMC_Lonely")),
			Entity(TEXT("asset:/Game/Input/IMC_Popular"), TEXT("asset"), TEXT("IMC_Popular")),
		},
		Edges,
		{
			// Identical chunk text: bm25 and the name boost tie; only references differ.
			Chunk(TEXT("c1"), TEXT("asset:/Game/Input/IMC_Lonely"), TEXT("player input mapping context")),
			Chunk(TEXT("c2"), TEXT("asset:/Game/Input/IMC_Popular"), TEXT("player input mapping context")),
		});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Search(TEXT("player input"), FString(), 10, 0));
	const TArray<TSharedPtr<FJsonValue>>* Hits = nullptr;
	if (!TestTrue(TEXT("search returns array"), Result.IsValid() && Result->TryGetArray(Hits))) { return false; }
	if (!TestEqual(TEXT("both entities hit"), Hits->Num(), 2)) { return false; }
	TestEqual(TEXT("referenced asset outranks unreferenced twin"),
		HitEntityId((*Hits)[0]), FString(TEXT("asset:/Game/Input/IMC_Popular")));
	const TSharedPtr<FJsonObject>* Top = nullptr;
	if (TestTrue(TEXT("hit object"), (*Hits)[0]->TryGetObject(Top)))
	{
		TestEqual(TEXT("inboundRefs reported"), (int32)(*Top)->GetNumberField(TEXT("inboundRefs")), 8);
	}
	return true;
}

/**
 * Children paging + class rollup: a level's capped children must round-robin across classes
 * (never 50 rocks), GetEntity must report a full childrenByClass rollup, and Children(id, filter)
 * must page one class. Regression test for the "969-actor map hid its one sky actor" failure.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQQueryChildrenTest, "GameIQ.Query.ChildrenRollupAndFilter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQQueryChildrenTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("children.db"));

	auto ActorEntity = [](const FString& Id, const FString& Name, const FString& Class, const TCHAR* Parent)
	{
		TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
		O->SetStringField(TEXT("id"), Id);
		O->SetStringField(TEXT("kind"), TEXT("level-actor"));
		O->SetStringField(TEXT("name"), Name);
		O->SetStringField(TEXT("path"), TEXT("/Game/Test"));
		O->SetStringField(TEXT("source"), TEXT("asset"));
		O->SetStringField(TEXT("parent"), Parent);
		TSharedRef<FJsonObject> D = MakeShared<FJsonObject>();
		D->SetStringField(TEXT("class"), Class);
		O->SetObjectField(TEXT("detail"), D);
		return MakeShared<FJsonValueObject>(O);
	};

	const TCHAR* Map = TEXT("asset:/Game/Maps/L");
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	TArray<TSharedPtr<FJsonValue>> Entities;
	Entities.Add(Entity(Map, TEXT("asset"), TEXT("L")));
	for (int32 i = 0; i < 5; ++i)
	{
		Entities.Add(ActorEntity(FString::Printf(TEXT("%s::actor::Rock%d"), Map, i),
			FString::Printf(TEXT("Rock%d"), i), TEXT("StaticMeshActor"), Map));
	}
	Entities.Add(ActorEntity(FString::Printf(TEXT("%s::actor::Sky"), Map), TEXT("Sky"), TEXT("Ultra_Dynamic_Sky_C"), Map));
	Entities.Add(ActorEntity(FString::Printf(TEXT("%s::actor::Lamp"), Map), TEXT("Lamp"), TEXT("PointLight"), Map));
	Store.IngestProducer(TEXT("test"), Entities, {}, {});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	// GetEntity with a cap of 3: round-robin must show all three classes, not three rocks.
	{
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::GetEntity(Map, /*Cap=*/3));
		const TSharedPtr<FJsonObject>* Payload = nullptr;
		if (!TestTrue(TEXT("entity payload"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
		const TArray<TSharedPtr<FJsonValue>>* Kids = nullptr;
		if (!TestTrue(TEXT("children array"), (*Payload)->TryGetArrayField(TEXT("children"), Kids))) { return false; }
		if (!TestEqual(TEXT("children capped"), Kids->Num(), 3)) { return false; }
		TSet<FString> Classes;
		for (const TSharedPtr<FJsonValue>& K : *Kids)
		{
			Classes.Add(K->AsObject()->GetObjectField(TEXT("detail"))->GetStringField(TEXT("class")));
		}
		TestEqual(TEXT("one child per class under the cap"), Classes.Num(), 3);

		const TArray<TSharedPtr<FJsonValue>>* Rollup = nullptr;
		if (!TestTrue(TEXT("childrenByClass present"), (*Payload)->TryGetArrayField(TEXT("childrenByClass"), Rollup))) { return false; }
		TestEqual(TEXT("rollup covers all classes"), Rollup->Num(), 3);
		TestEqual(TEXT("rollup ordered by count"),
			(*Rollup)[0]->AsObject()->GetStringField(TEXT("class")), FString(TEXT("StaticMeshActor")));
		TestEqual(TEXT("rollup counts full set"),
			(int32)(*Rollup)[0]->AsObject()->GetNumberField(TEXT("count")), 5);
		TestTrue(TEXT("truncation note present"), (*Payload)->HasField(TEXT("note")));
	}

	// Children with a class filter pages exactly that class.
	{
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Children(Map, TEXT("Light"), 50, 0));
		const TSharedPtr<FJsonObject>* Payload = nullptr;
		if (!TestTrue(TEXT("children payload"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
		TestEqual(TEXT("filter total"), (int32)(*Payload)->GetNumberField(TEXT("total")), 1);
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (!TestTrue(TEXT("rows array"), (*Payload)->TryGetArrayField(TEXT("children"), Rows))) { return false; }
		if (!TestEqual(TEXT("one light"), Rows->Num(), 1)) { return false; }
		TestEqual(TEXT("light name"), (*Rows)[0]->AsObject()->GetStringField(TEXT("name")), FString(TEXT("Lamp")));
	}

	// Unfiltered Children reports the full child count even when the page is small.
	{
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Children(Map, FString(), 2, 0));
		const TSharedPtr<FJsonObject>* Payload = nullptr;
		if (!TestTrue(TEXT("children payload"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
		TestEqual(TEXT("total is uncapped"), (int32)(*Payload)->GetNumberField(TEXT("total")), 7);
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (!TestTrue(TEXT("rows array"), (*Payload)->TryGetArrayField(TEXT("children"), Rows))) { return false; }
		TestEqual(TEXT("page limited"), Rows->Num(), 2);
	}
	return true;
}

/**
 * Island penalty (issue #13): a sample pack that only references itself must not outrank a real
 * gameplay asset that is leaned on from outside its folder — the NiagaraExamples failure shape.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQQueryIslandPenaltyTest, "GameIQ.Query.SelfContainedIslandPenalty",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQQueryIslandPenaltyTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("island.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	TArray<TSharedPtr<FJsonValue>> Edges;
	// The island: five intra-pack references — plenty of inbound, none external.
	for (int32 i = 0; i < 5; ++i)
	{
		Edges.Add(Edge(*FString::Printf(TEXT("asset:/Game/SamplePack/BP_Demo%d"), i),
			TEXT("asset:/Game/SamplePack/BP_ShowcasePlayer"), TEXT("references")));
	}
	// The real asset: two references from another folder.
	Edges.Add(Edge(TEXT("asset:/Game/Modes/BP_GameMode"), TEXT("asset:/Game/Blueprints/BP_Player"), TEXT("references")));
	Edges.Add(Edge(TEXT("asset:/Game/Maps/L1"), TEXT("asset:/Game/Blueprints/BP_Player"), TEXT("placed-in-level")));
	Store.IngestProducer(TEXT("test"),
		{
			// Insertion order + inbound count both favor the island so the test fails without the penalty.
			Entity(TEXT("asset:/Game/SamplePack/BP_ShowcasePlayer"), TEXT("blueprint"), TEXT("BP_ShowcasePlayer"), nullptr, TEXT("/Game/SamplePack/BP_ShowcasePlayer")),
			Entity(TEXT("asset:/Game/SamplePack/BP_Demo0"), TEXT("blueprint"), TEXT("BP_Demo0"), nullptr, TEXT("/Game/SamplePack/BP_Demo0")),
			Entity(TEXT("asset:/Game/SamplePack/BP_Demo1"), TEXT("blueprint"), TEXT("BP_Demo1"), nullptr, TEXT("/Game/SamplePack/BP_Demo1")),
			Entity(TEXT("asset:/Game/SamplePack/BP_Demo2"), TEXT("blueprint"), TEXT("BP_Demo2"), nullptr, TEXT("/Game/SamplePack/BP_Demo2")),
			Entity(TEXT("asset:/Game/SamplePack/BP_Demo3"), TEXT("blueprint"), TEXT("BP_Demo3"), nullptr, TEXT("/Game/SamplePack/BP_Demo3")),
			Entity(TEXT("asset:/Game/SamplePack/BP_Demo4"), TEXT("blueprint"), TEXT("BP_Demo4"), nullptr, TEXT("/Game/SamplePack/BP_Demo4")),
			Entity(TEXT("asset:/Game/Blueprints/BP_Player"), TEXT("blueprint"), TEXT("BP_Player"), nullptr, TEXT("/Game/Blueprints/BP_Player")),
			Entity(TEXT("asset:/Game/Modes/BP_GameMode"), TEXT("blueprint"), TEXT("BP_GameMode"), nullptr, TEXT("/Game/Modes/BP_GameMode")),
			Entity(TEXT("asset:/Game/Maps/L1"), TEXT("asset"), TEXT("L1"), nullptr, TEXT("/Game/Maps/L1")),
		},
		Edges,
		{
			// Identical chunk text: bm25 and the name boost tie; only the reference shapes differ.
			Chunk(TEXT("c1"), TEXT("asset:/Game/SamplePack/BP_ShowcasePlayer"), TEXT("player character pawn blueprint")),
			Chunk(TEXT("c2"), TEXT("asset:/Game/Blueprints/BP_Player"), TEXT("player character pawn blueprint")),
		});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Search(TEXT("player character pawn"), FString(), 10, 0));
	const TArray<TSharedPtr<FJsonValue>>* Hits = nullptr;
	if (!TestTrue(TEXT("search returns array"), Result.IsValid() && Result->TryGetArray(Hits))) { return false; }
	if (!TestTrue(TEXT("both entities hit"), Hits->Num() >= 2)) { return false; }
	TestEqual(TEXT("externally-referenced asset outranks the self-contained island"),
		HitEntityId((*Hits)[0]), FString(TEXT("asset:/Game/Blueprints/BP_Player")));
	const TSharedPtr<FJsonObject>* Top = nullptr;
	if (TestTrue(TEXT("hit object"), (*Hits)[0]->TryGetObject(Top)))
	{
		TestEqual(TEXT("externalRefs reported"), (int32)(*Top)->GetNumberField(TEXT("externalRefs")), 2);
	}
	return true;
}

/**
 * Id resolution (issues #11/#12): UE-prefixed cpp ids must resolve to the stored stripped form,
 * and a genuinely unknown id must return an explicit not-found with did-you-mean suggestions —
 * never a truthy-but-empty shell (the "no inbound references" false-conclusion bug).
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQQueryIdResolutionTest, "GameIQ.Query.PrefixedIdResolutionAndNotFound",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQQueryIdResolutionTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("idresolve.db"));

	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"),
		{
			Entity(TEXT("cpp:EnemyAIController"), TEXT("cpp-class"), TEXT("EnemyAIController"), nullptr, TEXT("Source/Enemy/AI/EnemyAIController.h")),
			Entity(TEXT("asset:/Game/AI/BP_EnemyAIController"), TEXT("blueprint"), TEXT("BP_EnemyAIController"), nullptr, TEXT("/Game/AI/BP_EnemyAIController")),
		},
		{
			Edge(TEXT("asset:/Game/AI/BP_EnemyAIController"), TEXT("cpp:EnemyAIController"), TEXT("inherits")),
		},
		{});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	// Prefixed spelling resolves to the stored entity (the row nests under result["entity"]).
	{
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::GetEntity(TEXT("cpp:AEnemyAIController"), 10));
		const TSharedPtr<FJsonObject>* Obj = nullptr;
		if (!TestTrue(TEXT("get_entity object"), Result.IsValid() && Result->TryGetObject(Obj))) { return false; }
		const TSharedPtr<FJsonObject>* EntityObj = nullptr;
		if (!TestTrue(TEXT("entity field"), (*Obj)->TryGetObjectField(TEXT("entity"), EntityObj))) { return false; }
		TestEqual(TEXT("resolved id"), (*EntityObj)->GetStringField(TEXT("id")), FString(TEXT("cpp:EnemyAIController")));
		TestEqual(TEXT("resolvedFrom recorded"), (*EntityObj)->GetStringField(TEXT("resolvedFrom")), FString(TEXT("cpp:AEnemyAIController")));
	}
	// ...and its references are reachable through the prefixed spelling too (the actual footgun).
	{
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::References(TEXT("cpp:AEnemyAIController"), TEXT("in"), 1, FString(), FString(), 50, 0));
		const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
		if (!TestTrue(TEXT("references array"), Result.IsValid() && Result->TryGetArray(Rows))) { return false; }
		TestEqual(TEXT("inbound reference found via prefixed id"), Rows->Num(), 1);
	}
	// Unknown ids answer not-found + didYouMean, not an empty shell. Wrong-kind-prefix mistake:
	// the name part exists, the id doesn't — suggestions must surface the real ids.
	{
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::References(TEXT("asset:/Game/AI/EnemyAIController"), TEXT("in"), 1, FString(), FString(), 50, 0));
		const TSharedPtr<FJsonObject>* Obj = nullptr;
		if (!TestTrue(TEXT("not-found is an object"), Result.IsValid() && Result->TryGetObject(Obj))) { return false; }
		TestTrue(TEXT("error field present"), (*Obj)->HasField(TEXT("error")));
		const TArray<TSharedPtr<FJsonValue>>* Suggestions = nullptr;
		if (!TestTrue(TEXT("didYouMean present"), (*Obj)->TryGetArrayField(TEXT("didYouMean"), Suggestions))) { return false; }
		TestTrue(TEXT("suggests a real id"), Suggestions->Num() >= 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQContextBudgetTest, "GameIQ.Query.ContextBudgetAndBlueprintExport",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQContextBudgetTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("context.db"));
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"),
		{
			Entity(TEXT("asset:/Game/Test/BP_Combat"), TEXT("blueprint"), TEXT("BP_Combat"), nullptr, TEXT("/Game/Test/BP_Combat")),
			Entity(TEXT("asset:/Game/Test/BP_Combat::fn::Fire"), TEXT("bp-function"), TEXT("Fire"), TEXT("asset:/Game/Test/BP_Combat")),
			Entity(TEXT("asset:/Game/Test/W_Rifle"), TEXT("asset"), TEXT("W_Rifle")),
		},
		{ Edge(TEXT("asset:/Game/Test/BP_Combat"), TEXT("asset:/Game/Test/W_Rifle"), TEXT("references")) },
		{
			Chunk(TEXT("combat-summary"), TEXT("asset:/Game/Test/BP_Combat"), TEXT("combat weapon firing reload blueprint")),
			Chunk(TEXT("fire-logic"), TEXT("asset:/Game/Test/BP_Combat::fn::Fire"), TEXT("Fire checks ammo then spawns projectile and decrements ammo")),
			Chunk(TEXT("rifle-summary"), TEXT("asset:/Game/Test/W_Rifle"), TEXT("combat weapon rifle asset")),
		});
	Store.Close();
	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const FString Explain = GameIQQuery::Explain(TEXT("combat weapon"), 8, TEXT("summary"), 1200,
		TEXT("blueprint"), 1, TEXT("json"));
	TestTrue(TEXT("Explain honors exact character budget"), Explain.Len() <= 1200);
	const TSharedPtr<FJsonValue> ExplainResult = ParseResult(Explain);
	const TSharedPtr<FJsonObject>* ExplainObject = nullptr;
	if (!TestTrue(TEXT("Explain returns an object"), ExplainResult.IsValid() && ExplainResult->TryGetObject(ExplainObject))) { return false; }
	const TArray<TSharedPtr<FJsonValue>>* Seeds = nullptr;
	if (!TestTrue(TEXT("Explain returns seeds"), (*ExplainObject)->TryGetArrayField(TEXT("seeds"), Seeds))) { return false; }
	for (const TSharedPtr<FJsonValue>& Seed : *Seeds)
	{
		TestEqual(TEXT("kind filter is respected"), Seed->AsObject()->GetStringField(TEXT("kind")), FString(TEXT("blueprint")));
	}

	const FString Blueprint = GameIQQuery::GetBlueprintContext(TEXT("/Game/Test/BP_Combat"), TEXT("logic"), 1800, TEXT("json"));
	TestTrue(TEXT("Blueprint export honors budget"), Blueprint.Len() <= 1800);
	const TSharedPtr<FJsonValue> BlueprintResult = ParseResult(Blueprint);
	const TSharedPtr<FJsonObject>* BlueprintObject = nullptr;
	if (!TestTrue(TEXT("Blueprint payload"), BlueprintResult.IsValid() && BlueprintResult->TryGetObject(BlueprintObject))) { return false; }
	TestEqual(TEXT("Blueprint path resolves"), (*BlueprintObject)->GetObjectField(TEXT("entity"))->GetStringField(TEXT("id")),
		FString(TEXT("asset:/Game/Test/BP_Combat")));
	TestTrue(TEXT("Blueprint logic chunks included"), (*BlueprintObject)->GetNumberField(TEXT("totalChunks")) >= 2);
	const FString Markdown = GameIQQuery::Explain(TEXT("combat weapon"), 8, TEXT("standard"), 1400,
		FString(), 1, TEXT("markdown"));
	TestTrue(TEXT("Markdown Explain honors budget"), Markdown.Len() <= 1400);
	TestTrue(TEXT("Markdown Explain renders content"), Markdown.Contains(TEXT("# GameIQ context")));
	const FString BlueprintMarkdown = GameIQQuery::GetBlueprintContext(TEXT("asset:/Game/Test/BP_Combat"),
		TEXT("logic"), 1800, TEXT("markdown"));
	TestTrue(TEXT("Blueprint Markdown honors budget"), BlueprintMarkdown.Len() <= 1800);
	TestTrue(TEXT("Blueprint Markdown renders content"), BlueprintMarkdown.Contains(TEXT("# BP_Combat")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQGraphExportTest, "GameIQ.Query.DeterministicGraphExport",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQGraphExportTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("graph.db"));
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"),
		{
			Entity(TEXT("asset:/Game/A"), TEXT("blueprint"), TEXT("A")),
			Entity(TEXT("asset:/Game/B"), TEXT("blueprint"), TEXT("B")),
			Entity(TEXT("asset:/Game/C"), TEXT("asset"), TEXT("C")),
			Entity(TEXT("cpp:CombatComponent"), TEXT("cpp-class"), TEXT("CombatComponent"), nullptr, TEXT("Source/CombatComponent.h")),
		},
		{
			Edge(TEXT("asset:/Game/A"), TEXT("asset:/Game/B"), TEXT("calls")),
			Edge(TEXT("asset:/Game/B"), TEXT("asset:/Game/A"), TEXT("calls")),
			Edge(TEXT("asset:/Game/B"), TEXT("asset:/Game/C"), TEXT("references")),
			Edge(TEXT("asset:/Game/A"), TEXT("cpp:CombatComponent"), TEXT("inherits")),
			Edge(TEXT("asset:/Game/A"), TEXT("external:CombatService"), TEXT("calls")),
		}, {});
	Store.Close();
	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const FString Mermaid = GameIQQuery::ExportGraph(TEXT("asset:/Game/A"), TEXT("mermaid"), TEXT("out"), 3,
		TEXT("calls"), TEXT("blueprint"), 10);
	TestEqual(TEXT("export is deterministic"), Mermaid, GameIQQuery::ExportGraph(TEXT("asset:/Game/A"), TEXT("mermaid"),
		TEXT("out"), 3, TEXT("calls"), TEXT("blueprint"), 10));
	TestTrue(TEXT("Mermaid emitted"), Mermaid.Contains(TEXT("graph LR")) && Mermaid.Contains(TEXT("-->|calls|")));
	const FString Dot = GameIQQuery::ExportGraph(TEXT("asset:/Game/A"), TEXT("dot"), TEXT("both"), 2,
		FString(), FString(), 2);
	TestTrue(TEXT("DOT emitted"), Dot.Contains(TEXT("digraph GameIQ")));
	const TSharedPtr<FJsonValue> CappedResult = ParseResult(Dot);
	const TSharedPtr<FJsonObject>* CappedObject = nullptr;
	if (!TestTrue(TEXT("capped graph payload"), CappedResult.IsValid() && CappedResult->TryGetObject(CappedObject))) { return false; }
	TestEqual(TEXT("node cap respected"), (*CappedObject)->GetArrayField(TEXT("nodes")).Num(), 2);
	const FString JsonGraph = GameIQQuery::ExportGraph(TEXT("asset:/Game/A"), TEXT("json"), TEXT("both"), 2,
		FString(), FString(), 10);
	TestTrue(TEXT("mixed Blueprint/C++/asset graph exported"), JsonGraph.Contains(TEXT("cpp:CombatComponent")) &&
		JsonGraph.Contains(TEXT("asset:/Game/C")));
	TestTrue(TEXT("unknown external target retained"), JsonGraph.Contains(TEXT("external:CombatService")) &&
		JsonGraph.Contains(TEXT("unknown")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQSnapshotChangesTest, "GameIQ.Snapshots.SemanticChanges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQSnapshotChangesTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("snapshots.db"));
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	const TSharedPtr<FJsonValue> RemovedEntity = Entity(TEXT("asset:/Game/Test/RemovedAsset"), TEXT("asset"),
		TEXT("RemovedAsset"), nullptr, TEXT("/Game/Test/RemovedAsset"));
	RemovedEntity->AsObject()->SetStringField(TEXT("summary"), TEXT("exists only before the run"));
	const TSharedPtr<FJsonValue> OldVariable = Entity(TEXT("asset:/Game/Test/BP_Same::var::Ammo"), TEXT("bp-variable"),
		TEXT("Ammo"), TEXT("asset:/Game/Test/BP_Same"));
	TSharedRef<FJsonObject> OldVariableDetail = MakeShared<FJsonObject>();
	OldVariableDetail->SetStringField(TEXT("default"), TEXT("10"));
	OldVariable->AsObject()->SetObjectField(TEXT("detail"), OldVariableDetail);
	Store.IngestProducer(TEXT("test"),
		{
			Entity(TEXT("asset:/Game/Test/BP_Old"), TEXT("blueprint"), TEXT("BP_Old"), nullptr, TEXT("/Game/Test/BP_Old")),
			Entity(TEXT("asset:/Game/Test/BP_Same"), TEXT("blueprint"), TEXT("BP_Same"), nullptr, TEXT("/Game/Test/BP_Same")),
			OldVariable,
			Entity(TEXT("asset:/Game/Test/BP_Same::component::Mesh"), TEXT("bp-component"), TEXT("Mesh"), TEXT("asset:/Game/Test/BP_Same")),
			RemovedEntity,
		},
		{}, { Chunk(TEXT("logic"), TEXT("asset:/Game/Test/BP_Old"), TEXT("old blueprint logic")) });
	Store.Close();
	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };

	const TSharedPtr<FJsonValue> SnapshotResult = ParseResult(GameIQSnapshots::Create(TEXT("before"), TEXT("{\"run\":\"automation\"}")));
	const TSharedPtr<FJsonObject>* SnapshotObject = nullptr;
	if (!TestTrue(TEXT("snapshot created"), SnapshotResult.IsValid() && SnapshotResult->TryGetObject(SnapshotObject))) { return false; }
	const FString SnapshotId = (*SnapshotObject)->GetStringField(TEXT("id"));

	if (!TestTrue(TEXT("re-open"), Store.OpenAtPath(DbPath))) { return false; }
	const TSharedPtr<FJsonValue> CreatedEntity = Entity(TEXT("asset:/Game/Test/NewAsset"), TEXT("asset"), TEXT("NewAsset"));
	CreatedEntity->AsObject()->SetStringField(TEXT("summary"), TEXT("exists only after the run"));
	const TSharedPtr<FJsonValue> NewVariable = Entity(TEXT("asset:/Game/Test/BP_Same::var::Ammo"), TEXT("bp-variable"),
		TEXT("Ammo"), TEXT("asset:/Game/Test/BP_Same"));
	TSharedRef<FJsonObject> NewVariableDetail = MakeShared<FJsonObject>();
	NewVariableDetail->SetStringField(TEXT("default"), TEXT("20"));
	NewVariable->AsObject()->SetObjectField(TEXT("detail"), NewVariableDetail);
	Store.IngestProducer(TEXT("test"),
		{
			Entity(TEXT("asset:/Game/Test/BP_New"), TEXT("blueprint"), TEXT("BP_New"), nullptr, TEXT("/Game/Test/BP_New")),
			Entity(TEXT("asset:/Game/Test/BP_Same"), TEXT("blueprint"), TEXT("BP_Same"), nullptr, TEXT("/Game/Test/BP_Same")),
			NewVariable,
			Entity(TEXT("asset:/Game/Test/BP_Same::fn::Reload"), TEXT("bp-function"), TEXT("Reload"), TEXT("asset:/Game/Test/BP_Same")),
			CreatedEntity,
		},
		{ Edge(TEXT("asset:/Game/Test/BP_New"), TEXT("asset:/Game/Test/NewAsset"), TEXT("references")) },
		{ Chunk(TEXT("logic"), TEXT("asset:/Game/Test/BP_New"), TEXT("new blueprint logic")) });
	Store.Close();
	const TSharedPtr<FJsonValue> ChangesResult = ParseResult(GameIQSnapshots::Changes(SnapshotId, TEXT("current"),
		FString(), FString(), 50, 0));
	const TSharedPtr<FJsonObject>* ChangesObject = nullptr;
	if (!TestTrue(TEXT("changes payload"), ChangesResult.IsValid() && ChangesResult->TryGetObject(ChangesObject))) { return false; }
	const TArray<TSharedPtr<FJsonValue>>& Changes = (*ChangesObject)->GetArrayField(TEXT("changes"));
	bool bRename = false, bCreated = false, bDeleted = false, bRelationship = false, bLogic = false;
	bool bVariableChanged = false, bComponentDeleted = false, bFunctionCreated = false;
	for (const TSharedPtr<FJsonValue>& Change : Changes)
	{
		const FString Type = Change->AsObject()->GetStringField(TEXT("type"));
		bRename |= Type == TEXT("renamed"); bCreated |= Type == TEXT("created");
		bDeleted |= Type == TEXT("deleted"); bLogic |= Type == TEXT("blueprint-logic-changed");
		bRelationship |= Type == TEXT("relationship-added");
		bVariableChanged |= Type == TEXT("blueprint-variable-changed");
		bComponentDeleted |= Type == TEXT("blueprint-component-deleted");
		bFunctionCreated |= Type == TEXT("blueprint-function-created");
	}
	TestTrue(TEXT("rename detected"), bRename);
	TestTrue(TEXT("creation detected"), bCreated);
	TestTrue(TEXT("deletion detected"), bDeleted);
	TestTrue(TEXT("relationship detected"), bRelationship);
	TestTrue(TEXT("Blueprint logic change detected"), bLogic);
	TestTrue(TEXT("Blueprint variable/default change is semantic"), bVariableChanged);
	TestTrue(TEXT("Blueprint component deletion is semantic"), bComponentDeleted);
	TestTrue(TEXT("Blueprint function creation is semantic"), bFunctionCreated);
	const TSharedPtr<FJsonValue> RemovedResult = ParseResult(GameIQSnapshots::Remove(SnapshotId));
	const TSharedPtr<FJsonObject>* RemovedObject = nullptr;
	TestTrue(TEXT("snapshot can be removed"), RemovedResult.IsValid() && RemovedResult->TryGetObject(RemovedObject) &&
		(*RemovedObject)->GetBoolField(TEXT("removed")));
	return true;
}

// ---- post-jam review issues (#26-#37) ------------------------------------------------------

namespace GameIQTestUtil
{
	/** Fresh empty directory under Intermediate/GameIQTests. */
	FString TempDir(const TCHAR* Name)
	{
		const FString Dir = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("GameIQTests"), Name));
		IFileManager::Get().DeleteDirectory(*Dir, false, true);
		IFileManager::Get().MakeDirectory(*Dir, true);
		return Dir;
	}

	void WriteFile(const FString& Path, const FString& Text = TEXT("x"))
	{
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
		FFileHelper::SaveStringToFile(Text, *Path);
	}

	TSharedPtr<FJsonValue> EntityWithDetail(const TCHAR* Id, const TCHAR* Kind, const TCHAR* Name,
		const TSharedRef<FJsonObject>& Detail, const TCHAR* Parent = nullptr, const TCHAR* Authority = nullptr)
	{
		TSharedPtr<FJsonValue> V = Entity(Id, Kind, Name, Parent);
		V->AsObject()->SetObjectField(TEXT("detail"), Detail);
		if (Authority) { V->AsObject()->SetStringField(TEXT("authority"), Authority); }
		return V;
	}

	TSharedPtr<FJsonValue> EdgeVia(const TCHAR* Src, const TCHAR* Dst, const TCHAR* Type, const TCHAR* Via)
	{
		TSharedPtr<FJsonValue> V = Edge(Src, Dst, Type);
		TSharedRef<FJsonObject> Attrs = MakeShared<FJsonObject>();
		Attrs->SetStringField(TEXT("via"), Via);
		V->AsObject()->SetObjectField(TEXT("attrs"), Attrs);
		return V;
	}

	TSet<FString> IdsOf(const TArray<TSharedPtr<FJsonValue>>& Rows)
	{
		TSet<FString> Out;
		for (const TSharedPtr<FJsonValue>& R : Rows) { Out.Add(R->AsObject()->GetStringField(TEXT("id"))); }
		return Out;
	}
}

/** Issue #30: the walk skips every dot-directory and linked git worktrees (a `.git` FILE pointing
 *  into worktrees/), keeps nested clones (a `.git` directory) and submodules (a `.git` file
 *  pointing into modules/), and honours exclude globs from gameiq.config.json. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQWalkSkipTest, "GameIQ.Walk.SkipsDotDirsWorktreesAndGlobs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQWalkSkipTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString Root = TempDir(TEXT("walk"));
	WriteFile(Root / TEXT("Docs/Design.md"));
	WriteFile(Root / TEXT(".claude/worktrees/wf_1/Docs/Design.md"));
	WriteFile(Root / TEXT(".vscode/notes.md"));
	WriteFile(Root / TEXT("Linked/.git"), TEXT("gitdir: E:/elsewhere/.git/worktrees/linked"));
	WriteFile(Root / TEXT("Linked/Docs/Design.md"));
	WriteFile(Root / TEXT("Nested/.git/HEAD"), TEXT("ref: refs/heads/main"));
	WriteFile(Root / TEXT("Nested/Readme.md"));
	WriteFile(Root / TEXT("Plugins/Sub/.git"), TEXT("gitdir: ../../.git/modules/Plugins/Sub"));
	WriteFile(Root / TEXT("Plugins/Sub/Readme.md"));
	WriteFile(Root / TEXT("Docs/Archive2025/Old.md"));
	WriteFile(Root / TEXT("Docs/Draft.bak.md"));
	WriteFile(Root / TEXT("gameiq.config.json"), TEXT("{ \"exclude\": [\"Docs/Archive*\", \"*.bak.md\"] }"));

	TSet<FString> Rel;
	for (const FString& F : GameIQWalk::WalkFiles(Root, { TEXT(".md") })) { Rel.Add(GameIQWalk::RelPath(Root, F)); }

	TestTrue(TEXT("project doc kept"), Rel.Contains(TEXT("Docs/Design.md")));
	TestTrue(TEXT("nested clone (.git directory) kept"), Rel.Contains(TEXT("Nested/Readme.md")));
	TestFalse(TEXT(".claude worktree copy skipped"), Rel.Contains(TEXT(".claude/worktrees/wf_1/Docs/Design.md")));
	TestFalse(TEXT("other dot-dir skipped"), Rel.Contains(TEXT(".vscode/notes.md")));
	TestFalse(TEXT("linked worktree (.git file) skipped"), Rel.Contains(TEXT("Linked/Docs/Design.md")));
	TestFalse(TEXT("directory glob excluded"), Rel.Contains(TEXT("Docs/Archive2025/Old.md")));
	TestFalse(TEXT("file glob excluded"), Rel.Contains(TEXT("Docs/Draft.bak.md")));
	TestTrue(TEXT("git submodule (.git file into modules/) kept"), Rel.Contains(TEXT("Plugins/Sub/Readme.md")));
	TestEqual(TEXT("exactly the three real docs"), Rel.Num(), 3);

	// The docs watcher filter applies the same rules.
	TestTrue(TEXT("watcher: project doc counts"), GameIQDocsFingerprint::IsDocFile(Root, Root / TEXT("Docs/Design.md")));
	TestFalse(TEXT("watcher: worktree doc ignored"), GameIQDocsFingerprint::IsDocFile(Root, Root / TEXT(".claude/worktrees/wf_1/Docs/Design.md")));
	TestFalse(TEXT("watcher: non-doc ignored"), GameIQDocsFingerprint::IsDocFile(Root, Root / TEXT("Docs/Design.uasset")));
	return true;
}

/** Issue #29: the docs fingerprint moves when a doc changes, and every write stamps a per-producer time. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQDocsFreshnessTest, "GameIQ.Docs.FingerprintAndPerProducerFreshness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQDocsFreshnessTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString Root = TempDir(TEXT("docsfresh"));
	WriteFile(Root / TEXT("Docs/GDD.md"), TEXT("# Final Take\nold title"));
	const FString Before = GameIQDocsFingerprint::Compute(Root);
	WriteFile(Root / TEXT("Docs/GDD.md"), TEXT("# Dead Reel\nnew title, longer text"));
	TestNotEqual(TEXT("fingerprint changes with the doc"), GameIQDocsFingerprint::Compute(Root), Before);
	WriteFile(Root / TEXT(".claude/worktrees/x/Docs/GDD.md"), TEXT("# copy"));
	const FString After = GameIQDocsFingerprint::Compute(Root);
	WriteFile(Root / TEXT(".claude/worktrees/x/Docs/GDD.md"), TEXT("# copy changed"));
	TestEqual(TEXT("worktree copies do not move the fingerprint"), GameIQDocsFingerprint::Compute(Root), After);

	const FString DbPath = Root / TEXT(".gameiq/index.db");
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("gameiq-docs@0.1.0"), { Entity(TEXT("doc:Docs/GDD.md"), TEXT("document"), TEXT("GDD")) }, {}, {});
	Store.IngestProducer(TEXT("gameiq-cpp@0.1.0"), { Entity(TEXT("cpp:Foo"), TEXT("cpp-class"), TEXT("Foo")) }, {}, {});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };
	TSharedPtr<FJsonObject> Root0;
	const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(GameIQQuery::Search(TEXT("GDD"), FString()));
	if (!TestTrue(TEXT("envelope parses"), FJsonSerializer::Deserialize(Reader, Root0) && Root0.IsValid())) { return false; }
	const TSharedPtr<FJsonObject> Index = Root0->GetObjectField(TEXT("index"));
	const TSharedPtr<FJsonObject>* BySource = nullptr;
	if (!TestTrue(TEXT("index.bySource present"), Index.IsValid() && Index->TryGetObjectField(TEXT("bySource"), BySource))) { return false; }
	TestTrue(TEXT("docs freshness reported"), (*BySource)->HasField(TEXT("docs")));
	TestTrue(TEXT("cpp freshness reported"), (*BySource)->HasField(TEXT("cpp")));
	return true;
}

/** Issue #31: self-edges are never stored, and 'unused' ignores doc links and the asset's own
 *  children, while assets named only by C++ literals are split out as possibly loaded by path. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQUnusedTest, "GameIQ.Query.UnusedIgnoresSelfDocAndChildEdges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQUnusedTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("unused.db"));
	auto Detail = [](const TCHAR* Class)
	{
		TSharedRef<FJsonObject> D = MakeShared<FJsonObject>();
		D->SetStringField(TEXT("assetClass"), Class);
		return D;
	};
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"),
		{
			EntityWithDetail(TEXT("asset:/Game/Anim/A_Orphan"), TEXT("asset"), TEXT("A_Orphan"), Detail(TEXT("AnimSequence"))),
			EntityWithDetail(TEXT("asset:/Game/Anim/A_DocOnly"), TEXT("asset"), TEXT("A_DocOnly"), Detail(TEXT("AnimSequence"))),
			EntityWithDetail(TEXT("asset:/Game/Anim/A_Used"), TEXT("asset"), TEXT("A_Used"), Detail(TEXT("AnimSequence"))),
			EntityWithDetail(TEXT("asset:/Game/Anim/A_ByLiteral"), TEXT("asset"), TEXT("A_ByLiteral"), Detail(TEXT("AnimSequence"))),
			EntityWithDetail(TEXT("asset:/Game/Anim/A_Idle_Seated_REX"), TEXT("asset"), TEXT("A_Idle_Seated_REX"), Detail(TEXT("AnimSequence"))),
			EntityWithDetail(TEXT("asset:/Game/Seq/LS_Scene"), TEXT("asset"), TEXT("LS_Scene"), Detail(TEXT("LevelSequence"))),
			EntityWithDetail(TEXT("asset:/Game/Maps/L_Main"), TEXT("asset"), TEXT("L_Main"), Detail(TEXT("World"))),
			EntityWithDetail(TEXT("asset:/Game/Maps/L_Main::actor::Lamp"), TEXT("level-actor"), TEXT("Lamp"), Detail(TEXT("PointLight")), TEXT("asset:/Game/Maps/L_Main")),
			EntityWithDetail(TEXT("doc:Docs/Anim.md#idle"), TEXT("doc-section"), TEXT("Idle"), Detail(TEXT("")), nullptr, TEXT("stated-intent")),
			Entity(TEXT("cpp:Director::Play"), TEXT("cpp-function"), TEXT("Play")),
		},
		{
			Edge(TEXT("asset:/Game/Anim/A_Orphan"), TEXT("asset:/Game/Anim/A_Orphan"), TEXT("references")), // self: dropped
			Edge(TEXT("doc:Docs/Anim.md#idle"), TEXT("asset:/Game/Anim/A_DocOnly"), TEXT("describes")),
			EdgeVia(TEXT("doc:Docs/Anim.md#idle"), TEXT("asset:/Game/Anim/A_DocOnly"), TEXT("references"), TEXT("mention")),
			Edge(TEXT("asset:/Game/Seq/LS_Scene"), TEXT("asset:/Game/Anim/A_Used"), TEXT("plays-anim")),
			Edge(TEXT("asset:/Game/Maps/L_Main::actor::Lamp"), TEXT("asset:/Game/Maps/L_Main"), TEXT("placed-in-level")),
			EdgeVia(TEXT("cpp:Director::Play"), TEXT("asset:/Game/Anim/A_ByLiteral"), TEXT("loads-by-path"), TEXT("/Game/Anim/A_ByLiteral.A_ByLiteral")),
			EdgeVia(TEXT("cpp:Director::Play"), TEXT("asset-pattern:/Game/Anim/A_Idle_Seated_*"), TEXT("loads-by-path"), TEXT("/Game/Anim/A_Idle_Seated_%s.A_Idle_Seated_%s")),
		},
		{});
	Store.Close();
	TestEqual(TEXT("self-edge not stored"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM edges WHERE src = dst")), (int64)0);

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };
	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::ProjectStats(TEXT("unused")));
	const TSharedPtr<FJsonObject>* Payload = nullptr;
	if (!TestTrue(TEXT("unused payload is an object"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
	const TSet<FString> Unused = IdsOf((*Payload)->GetArrayField(TEXT("unused")));
	const TSet<FString> ByPath = IdsOf((*Payload)->GetArrayField(TEXT("possiblyLoadedByPath")));
	TestTrue(TEXT("self-referencing orphan is unused"), Unused.Contains(TEXT("asset:/Game/Anim/A_Orphan")));
	TestTrue(TEXT("doc-only mention is still unused"), Unused.Contains(TEXT("asset:/Game/Anim/A_DocOnly")));
	TestTrue(TEXT("level referenced only by its own actors is unused"), Unused.Contains(TEXT("asset:/Game/Maps/L_Main")));
	TestFalse(TEXT("sequence-played anim is used"), Unused.Contains(TEXT("asset:/Game/Anim/A_Used")) || ByPath.Contains(TEXT("asset:/Game/Anim/A_Used")));
	TestTrue(TEXT("exact literal -> possibly loaded by path"), ByPath.Contains(TEXT("asset:/Game/Anim/A_ByLiteral")));
	TestTrue(TEXT("format-string pattern -> possibly loaded by path"), ByPath.Contains(TEXT("asset:/Game/Anim/A_Idle_Seated_REX")));
	TestFalse(TEXT("literal-loaded asset not listed as unused"), Unused.Contains(TEXT("asset:/Game/Anim/A_ByLiteral")));
	return true;
}

/** Issue #31 migration: an index written by the previous schema (v4, self-edges stored) upgrades
 *  in place on open — only the self-edges go, every real edge and row stays. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQSchemaV5UpgradeTest, "GameIQ.Store.UpgradesV4IndexDroppingOnlySelfEdges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQSchemaV5UpgradeTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("upgrade_v4.db"));
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"),
		{ Entity(TEXT("asset:/Game/A"), TEXT("asset"), TEXT("A")), Entity(TEXT("asset:/Game/B"), TEXT("asset"), TEXT("B")) },
		{ Edge(TEXT("asset:/Game/A"), TEXT("asset:/Game/B"), TEXT("depends-on")) },
		{ Chunk(TEXT("asset:/Game/A#summary"), TEXT("asset:/Game/A"), TEXT("alpha summary")) });
	Store.Close();

	// Put the file back into the v4 shape: a stored self-edge, no type index, user_version 4.
	{
		FSQLiteDatabase Db;
		if (!TestTrue(TEXT("raw open"), Db.Open(*DbPath, ESQLiteDatabaseOpenMode::ReadWrite))) { return false; }
		TestTrue(TEXT("plant self-edge"), Db.Execute(TEXT("INSERT INTO edges (src, dst, type, producer) VALUES ('asset:/Game/A', 'asset:/Game/A', 'references', 'test');")));
		TestTrue(TEXT("drop v5 index"), Db.Execute(TEXT("DROP INDEX IF EXISTS idx_edges_type;")));
		TestTrue(TEXT("back to v4"), Db.SetUserVersion(4));
		Db.Close();
	}
	TestEqual(TEXT("v4 file holds the self-edge"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM edges WHERE src = dst")), (int64)1);

	// The read-only query layer must already cope with the un-migrated file.
	{
		GameIQQuery::SetDbPathOverrideForTests(DbPath);
		ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };
		const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::ProjectStats(TEXT("unused")));
		const TSharedPtr<FJsonObject>* Payload = nullptr;
		if (!TestTrue(TEXT("unused answers on a v4 file"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
		TestTrue(TEXT("self-edge does not count as use before the migration"),
			IdsOf((*Payload)->GetArrayField(TEXT("unused"))).Contains(TEXT("asset:/Game/A")));
	}

	FGameIQStore Upgraded;
	if (!TestTrue(TEXT("v4 index opens with the new store"), Upgraded.OpenAtPath(DbPath))) { return false; }
	Upgraded.Close();
	TestEqual(TEXT("schema is v5"), CountRows(DbPath, TEXT("PRAGMA user_version")), (int64)5);
	TestEqual(TEXT("self-edge removed"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM edges WHERE src = dst")), (int64)0);
	TestEqual(TEXT("real edge kept"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM edges")), (int64)1);
	TestEqual(TEXT("entities kept"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM entities")), (int64)2);
	TestEqual(TEXT("chunks kept"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM chunks")), (int64)1);
	TestEqual(TEXT("full-text rows kept"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM chunks_fts WHERE chunks_fts MATCH 'alpha'")), (int64)1);
	TestEqual(TEXT("type index created"), CountRows(DbPath, TEXT("SELECT COUNT(*) FROM sqlite_master WHERE name = 'idx_edges_type'")), (int64)1);
	return true;
}

/** Issue #32: /Game string literals in code are found (comments ignored) and classified into
 *  exact asset targets and wildcard patterns. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQCodeLiteralsTest, "GameIQ.Cpp.AssetPathLiterals",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQCodeLiteralsTest::RunTest(const FString& Parameters)
{
	const FString Code = TEXT(R"cpp(
// "/Game/Commented/Out.Out" must not count
static const TCHAR* Music = TEXT("/Game/Audio/Music/MUS_Theme.MUS_Theme");
UClass* W = LoadClass<UUserWidget>(nullptr, TEXT("/Game/UI/WBP_Hud.WBP_Hud_C"));
const FString Idle = FString::Printf(TEXT("/Game/Anim/A_Idle_Seated_%s.A_Idle_Seated_%s"), *Speaker);
const FString Folder = TEXT("/Game/Audio/SFX/");
const FString Wound = FString(TEXT("/Game/UI/T_wound_")) + Kind;
/* "/Game/Block/Comment.Comment" */
)cpp");
	TMap<FString, FString> ByLiteral;
	for (const GameIQPaths::FLiteral& L : GameIQPaths::FindCodeLiterals(Code)) { ByLiteral.Add(L.Literal, L.Target); }
	TestEqual(TEXT("five literals, comments ignored"), ByLiteral.Num(), 5);
	TestEqual(TEXT("object path -> package"), ByLiteral.FindRef(TEXT("/Game/Audio/Music/MUS_Theme.MUS_Theme")), FString(TEXT("asset:/Game/Audio/Music/MUS_Theme")));
	TestEqual(TEXT("class path -> package"), ByLiteral.FindRef(TEXT("/Game/UI/WBP_Hud.WBP_Hud_C")), FString(TEXT("asset:/Game/UI/WBP_Hud")));
	TestEqual(TEXT("format string -> pattern"), ByLiteral.FindRef(TEXT("/Game/Anim/A_Idle_Seated_%s.A_Idle_Seated_%s")), FString(TEXT("asset-pattern:/Game/Anim/A_Idle_Seated_*")));
	TestEqual(TEXT("folder -> pattern"), ByLiteral.FindRef(TEXT("/Game/Audio/SFX/")), FString(TEXT("asset-pattern:/Game/Audio/SFX/*")));
	TestEqual(TEXT("name prefix -> pattern"), ByLiteral.FindRef(TEXT("/Game/UI/T_wound_")), FString(TEXT("asset-pattern:/Game/UI/T_wound_*")));

	const TArray<FString> InCell = GameIQPaths::FindPackages(TEXT("(Sound=\"/Script/Engine.SoundWave'/Game/VO/VO_REX_01.VO_REX_01'\",Anim=/Game/Anims/FA_REX_01.FA_REX_01)"));
	TestEqual(TEXT("cell text yields both packages"), InCell.Num(), 2);
	TestTrue(TEXT("soft path in quotes"), InCell.Contains(TEXT("/Game/VO/VO_REX_01")));
	return true;
}

/** Issue #33: the largest facet orders by on-disk size and rolls up by class and folder. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQLargestTest, "GameIQ.Query.LargestFacet",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQLargestTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString DbPath = TempDbPath(TEXT("largest.db"));
	auto Sized = [](const TCHAR* Class, double Bytes)
	{
		TSharedRef<FJsonObject> D = MakeShared<FJsonObject>();
		D->SetStringField(TEXT("assetClass"), Class);
		D->SetNumberField(TEXT("diskBytes"), Bytes);
		TSharedRef<FJsonObject> Facts = MakeShared<FJsonObject>();
		Facts->SetNumberField(TEXT("width"), 4096);
		D->SetObjectField(TEXT("facts"), Facts);
		return D;
	};
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	TArray<TSharedPtr<FJsonValue>> Entities = {
		EntityWithDetail(TEXT("asset:/Game/Pack/Tex/T_Big"), TEXT("asset"), TEXT("T_Big"), Sized(TEXT("Texture2D"), 50e6)),
		EntityWithDetail(TEXT("asset:/Game/Pack/Tex/T_Small"), TEXT("asset"), TEXT("T_Small"), Sized(TEXT("Texture2D"), 1e6)),
		EntityWithDetail(TEXT("asset:/Game/Game/Mesh/SM_Mid"), TEXT("asset"), TEXT("SM_Mid"), Sized(TEXT("StaticMesh"), 20e6)),
	};
	for (const TSharedPtr<FJsonValue>& E : Entities)
	{
		FString Id = E->AsObject()->GetStringField(TEXT("id"));
		E->AsObject()->SetStringField(TEXT("path"), Id.Mid(6));
	}
	Store.IngestProducer(TEXT("test"), Entities, {}, {});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };
	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::ProjectStats(TEXT("largest")));
	const TSharedPtr<FJsonObject>* Payload = nullptr;
	if (!TestTrue(TEXT("largest payload"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
	const TArray<TSharedPtr<FJsonValue>>& Top = (*Payload)->GetArrayField(TEXT("largest"));
	if (!TestEqual(TEXT("three sized assets"), Top.Num(), 3)) { return false; }
	TestEqual(TEXT("biggest first"), Top[0]->AsObject()->GetStringField(TEXT("id")), FString(TEXT("asset:/Game/Pack/Tex/T_Big")));
	TestTrue(TEXT("facts carried"), Top[0]->AsObject()->HasField(TEXT("facts")));
	const TArray<TSharedPtr<FJsonValue>>& ByClass = (*Payload)->GetArrayField(TEXT("byClass"));
	TestEqual(TEXT("textures lead the class rollup"), ByClass[0]->AsObject()->GetStringField(TEXT("assetClass")), FString(TEXT("Texture2D")));
	TestEqual(TEXT("class rollup sums"), (int64)ByClass[0]->AsObject()->GetNumberField(TEXT("diskBytes")), (int64)51000000);
	const TArray<TSharedPtr<FJsonValue>>& ByFolder = (*Payload)->GetArrayField(TEXT("byFolder"));
	TestEqual(TEXT("folder rollup"), ByFolder[0]->AsObject()->GetStringField(TEXT("folder")), FString(TEXT("/Game/Pack/Tex")));

	const TSharedPtr<FJsonValue> Filtered = ParseResult(GameIQQuery::ProjectStats(TEXT("largest:StaticMesh")));
	TestEqual(TEXT("class filter"), Filtered->AsObject()->GetArrayField(TEXT("largest")).Num(), 1);
	return true;
}

/** Issues #35/#26/#37: Doctor lists assets on disk but not indexed (by folder) and indexed assets
 *  that are gone, and warns when no agent file carries the guide or .gameiq/ is not gitignored. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQDoctorGapTest, "GameIQ.Query.DoctorDiskGapAndAgentGuide",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQDoctorGapTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString Root = TempDir(TEXT("doctorgap"));
	WriteFile(Root / TEXT("Content/Game/Hero.uasset"));
	WriteFile(Root / TEXT("Content/Adventure_Pack/Meshes/SM_Rock.uasset"));
	WriteFile(Root / TEXT("Content/Adventure_Pack/Meshes/SM_Tree.uasset"));
	WriteFile(Root / TEXT("Content/Maps/L_Main.umap"));
	WriteFile(Root / TEXT("Content/__ExternalActors__/Maps/L_Main/0/AB/X.uasset"));
	WriteFile(Root / TEXT(".git/HEAD"), TEXT("ref: refs/heads/main"));
	WriteFile(Root / TEXT("CLAUDE.md"), TEXT("# Project rules\nNothing about the index here."));

	const FString DbPath = Root / TEXT(".gameiq/index.db");
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("gameiq-ue-registry@0.1.0"),
		{
			Entity(TEXT("asset:/Game/Game/Hero"), TEXT("asset"), TEXT("Hero")),
			Entity(TEXT("asset:/Game/Maps/L_Main"), TEXT("asset"), TEXT("L_Main")),
			Entity(TEXT("asset:/Game/Old/Removed"), TEXT("asset"), TEXT("Removed")),
		}, {}, {});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };
	const TSharedPtr<FJsonValue> Result = ParseResult(GameIQQuery::Doctor());
	const TSharedPtr<FJsonObject>* Payload = nullptr;
	if (!TestTrue(TEXT("doctor payload"), Result.IsValid() && Result->TryGetObject(Payload))) { return false; }
	const TSharedPtr<FJsonObject> Gap = (*Payload)->GetObjectField(TEXT("diskVsIndex"));
	if (!TestTrue(TEXT("diskVsIndex present"), Gap.IsValid())) { return false; }
	TestEqual(TEXT("disk assets (OFPA excluded)"), (int32)Gap->GetNumberField(TEXT("diskAssets")), 4);
	TestEqual(TEXT("missing from index"), (int32)Gap->GetNumberField(TEXT("missingFromIndex")), 2);
	TestEqual(TEXT("gone from disk"), (int32)Gap->GetNumberField(TEXT("goneFromDisk")), 1);
	const TArray<TSharedPtr<FJsonValue>>& Folders = Gap->GetArrayField(TEXT("missingByFolder"));
	TestTrue(TEXT("gap grouped by folder"), Folders.Num() == 1 &&
		Folders[0]->AsObject()->GetStringField(TEXT("folder")) == TEXT("/Game/Adventure_Pack/Meshes"));
	TestFalse(TEXT("gap makes the index unhealthy"), (*Payload)->GetBoolField(TEXT("healthy")));

	const TArray<TSharedPtr<FJsonValue>>& Warnings = (*Payload)->GetArrayField(TEXT("warnings"));
	TestEqual(TEXT("guide + gitignore warnings"), Warnings.Num(), 2);

	// GenerateAgentConfig's gitignore step, then the warning clears.
	TestTrue(TEXT("gitignore updated"), GameIQAgentFiles::EnsureGitignore(Root));
	TestFalse(TEXT("second call is a no-op"), GameIQAgentFiles::EnsureGitignore(Root));
	WriteFile(Root / TEXT("AGENTS.md"), FString(GameIQAgentFiles::BeginMarker()) + TEXT("\nguide\n") + GameIQAgentFiles::EndMarker());
	const TSharedPtr<FJsonValue> After = ParseResult(GameIQQuery::Doctor());
	TestEqual(TEXT("warnings cleared"), After->AsObject()->GetArrayField(TEXT("warnings")).Num(), 0);
	return true;
}

/** Issue #36: snapshots record the git commit, and Changes resolves a git ref or an ISO time. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQSnapshotGitTest, "GameIQ.Snapshots.GitRefAndTimeResolution",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQSnapshotGitTest::RunTest(const FString& Parameters)
{
	using namespace GameIQTestUtil;
	const FString Root = TempDir(TEXT("snapgit"));
	FString Out;
	if (!GameIQGit::Run(Root, TEXT("init -q"), Out))
	{
		AddWarning(TEXT("git is not on PATH — skipping the git-ref part of the snapshot test"));
		return true;
	}
	GameIQGit::Run(Root, TEXT("-c user.email=t@t -c user.name=t commit -q --allow-empty -m first"), Out);
	FString Head, Branch;
	if (!TestTrue(TEXT("HEAD readable from files"), GameIQGit::ReadHead(Root, Head, Branch))) { return false; }
	TestEqual(TEXT("file read matches git"), Head, GameIQGit::ResolveCommit(Root, TEXT("HEAD")));

	const FString DbPath = Root / TEXT(".gameiq/index.db");
	FGameIQStore Store;
	if (!TestTrue(TEXT("open"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"), { Entity(TEXT("asset:/Game/A"), TEXT("asset"), TEXT("A")) }, {}, {});
	Store.Close();

	GameIQQuery::SetDbPathOverrideForTests(DbPath);
	ON_SCOPE_EXIT { GameIQQuery::SetDbPathOverrideForTests(FString()); };
	const FString SnapId = GameIQSnapshots::CreateForCommit(Head, Branch, 5);
	if (!TestFalse(TEXT("auto snapshot created"), SnapId.IsEmpty())) { return false; }
	TestTrue(TEXT("second call for the same commit is a no-op"), GameIQSnapshots::CreateForCommit(Head, Branch, 5).IsEmpty());
	TestEqual(TEXT("latest snapshot head"), GameIQSnapshots::LatestSnapshotGitHead(), Head);

	// New commit + index change, then "what changed since HEAD~1".
	GameIQGit::Run(Root, TEXT("-c user.email=t@t -c user.name=t commit -q --allow-empty -m second"), Out);
	if (!TestTrue(TEXT("reopen"), Store.OpenAtPath(DbPath))) { return false; }
	Store.IngestProducer(TEXT("test"), { Entity(TEXT("asset:/Game/A"), TEXT("asset"), TEXT("A")), Entity(TEXT("asset:/Game/B"), TEXT("asset"), TEXT("B")) }, {}, {});
	Store.Close();

	const TSharedPtr<FJsonValue> ByRef = ParseResult(GameIQSnapshots::Changes(TEXT("HEAD~1"), TEXT("current"), FString(), FString(), 50, 0));
	if (!TestTrue(TEXT("changes by git ref"), ByRef.IsValid() && ByRef->Type == EJson::Object)) { return false; }
	TestEqual(TEXT("ref resolved to the commit's snapshot"),
		ByRef->AsObject()->GetObjectField(TEXT("since"))->GetStringField(TEXT("id")), SnapId);
	TestTrue(TEXT("the entity created since that commit is reported"), ByRef->AsObject()->GetNumberField(TEXT("total")) >= 1);

	const TSharedPtr<FJsonValue> ByTime = ParseResult(GameIQSnapshots::Changes(
		(FDateTime::UtcNow() + FTimespan::FromHours(1)).ToIso8601(), TEXT("current"), FString(), FString(), 50, 0));
	TestTrue(TEXT("changes by ISO time"), ByTime.IsValid() && ByTime->Type == EJson::Object);

	GameIQSnapshots::Remove(SnapId);
	return true;
}

/** Materials a placed actor sets on its own mesh components (slot overrides, overlays) are what the
 *  level recipe links the actor to: listed per component (sorted by name) and slot, null slots and the
 *  mesh asset's own defaults (materials, slot overlays) skipped, and only what the scope rule keeps. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameIQActorMaterialsTest, "GameIQ.Assets.ActorMaterialOverrides",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameIQActorMaterialsTest::RunTest(const FString& Parameters)
{
	UPackage* Pkg = GetTransientPackage();
	auto NewMat = [Pkg](const TCHAR* Name)
	{
		return NewObject<UMaterialInstanceConstant>(Pkg, MakeUniqueObjectName(
			Pkg, UMaterialInstanceConstant::StaticClass(), FName(Name)));
	};
	UMaterialInstanceConstant* A = NewMat(TEXT("MI_TestA"));
	UMaterialInstanceConstant* B = NewMat(TEXT("MI_TestB"));
	UMaterialInstanceConstant* C = NewMat(TEXT("MI_TestOverlay"));
	UMaterialInstanceConstant* D = NewMat(TEXT("MI_TestSecond"));
	UMaterialInstanceConstant* E = NewMat(TEXT("MI_TestSlotOverlay"));
	UMaterialInstanceConstant* MeshMat = NewMat(TEXT("MI_TestMeshDefault"));
	UMaterialInstanceConstant* MeshOverlay = NewMat(TEXT("MI_TestMeshSlotOverlay"));

	// A mesh with two slots and its own defaults: a material on slot 0, a slot overlay on slot 1.
	UStaticMesh* Mesh = NewObject<UStaticMesh>(Pkg,
		MakeUniqueObjectName(Pkg, UStaticMesh::StaticClass(), TEXT("SM_GameIQTest")));
	Mesh->GetStaticMaterials().Add(FStaticMaterial(MeshMat, TEXT("Slot0")));
	FStaticMaterial Slot1(nullptr, TEXT("Slot1"));
	Slot1.OverlayMaterialInterface = MeshOverlay;
	Mesh->GetStaticMaterials().Add(Slot1);

	// No world needed: the actor's default mesh component and one added component are owned components.
	AStaticMeshActor* Actor = NewObject<AStaticMeshActor>(Pkg,
		MakeUniqueObjectName(Pkg, AStaticMeshActor::StaticClass(), TEXT("SMA_GameIQTest")));
	UStaticMeshComponent* First = Actor->GetStaticMeshComponent();
	UStaticMeshComponent* Second = NewObject<UStaticMeshComponent>(Actor, TEXT("SecondMesh"));
	ON_SCOPE_EXIT
	{
		for (UObject* Obj : TArray<UObject*>{ First, Second, Actor, Mesh, A, B, C, D, E, MeshMat, MeshOverlay })
		{
			if (Obj) { Obj->MarkAsGarbage(); }
		}
	};
	if (!TestNotNull(TEXT("default mesh component"), First)) { return false; }
	First->SetStaticMesh(Mesh);
	TArray<TObjectPtr<UMaterialInterface>> Merged;
	First->GetMaterialSlotsOverlayMaterial(Merged);
	TestTrue(TEXT("the engine's merged getter sees the mesh's slot overlay (the trap Collect avoids)"),
		Merged.IsValidIndex(1) && Merged[1] == MeshOverlay);

	auto Rows = [](const TArray<GameIQActorMaterials::FEntry>& Found)
	{
		TArray<FString> Out;
		for (const GameIQActorMaterials::FEntry& Entry : Found)
		{
			Out.Add(FString::Printf(TEXT("%s|%s|%d|%s"), *Entry.Component, Entry.Kind, Entry.Slot,
				*Entry.Material->GetName()));
		}
		return FString::Join(Out, TEXT(" ; "));
	};
	auto KeepAll = [](const UMaterialInterface*) { return true; };

	TestEqual(TEXT("the mesh's own material and slot overlay are not the actor's"),
		Rows(GameIQActorMaterials::Collect(Actor, KeepAll)), FString());

	First->SetMaterial(0, A);
	First->SetMaterial(2, B); // past the mesh's 2 slots (the array grows); slot 1 stays null: not listed
	First->SetOverlayMaterial(C);
	First->SetOverlayMaterial(E, true, 0);
	Second->SetMaterial(0, D);
	const FString F = First->GetName();
	TestTrue(TEXT("the added component sorts before the default one (the expected order below)"),
		FString(TEXT("SecondMesh")) < F);
	const TArray<FString> Expected = {
		TEXT("SecondMesh|material-override|0|") + D->GetName(),
		F + TEXT("|material-override|0|") + A->GetName(),
		F + TEXT("|material-override|2|") + B->GetName(),
		F + TEXT("|overlay-material|-1|") + C->GetName(),
		F + TEXT("|overlay-material|0|") + E->GetName(),
	};
	TestEqual(TEXT("overrides, overlay and slot overlay per component (by name) and slot"),
		Rows(GameIQActorMaterials::Collect(Actor, KeepAll)), FString::Join(Expected, TEXT(" ; ")));

	First->SetOverlayMaterial(nullptr, true, 0);
	TestEqual(TEXT("a cleared slot overlay is gone"), Rows(GameIQActorMaterials::Collect(Actor, KeepAll)),
		FString::Join(TArray<FString>{ Expected[0], Expected[1], Expected[2], Expected[3] }, TEXT(" ; ")));

	TestEqual(TEXT("the scope rule drops what it refuses"),
		Rows(GameIQActorMaterials::Collect(Actor, [B, D](const UMaterialInterface* Mat) { return Mat != B && Mat != D; })),
		FString::Join(TArray<FString>{ Expected[1], Expected[3] }, TEXT(" ; ")));

	TestEqual(TEXT("a null actor lists none"),
		GameIQActorMaterials::Collect(static_cast<const AActor*>(nullptr), KeepAll).Num(), 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
