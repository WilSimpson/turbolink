// Automation tests of the TurboLink runtime pieces that need no server: enum mapping, tracing headers,
// service-config generation, service audiences and optional fields. Run with "Automation RunTests MMO.Api.TurboLink".
#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "SMmoCharacterV1/CharacterGameServerServiceMarshaling.h"
#include "SMmoIdentityV1/AccountServiceMarshaling.h"
#include "SMmoInventoryV1/InventoryGameServerServiceMarshaling.h"
#include "TurboLinkGrpcConfig.h"
#include "TurboLinkGrpcEnumCast.h"
#include "TurboLinkGrpcManager_Private.h"
#include "TurboLinkGrpcService.h"
#include "TurboLinkGrpcTracing.h"
#include "TurboLinkMethodTable.h"

namespace TurboLinkGrpcTestsDetail
{
	bool IsLowerHex(const FString& Value, int32 Length)
	{
		if (Value.Len() != Length)
		{
			return false;
		}
		for (TCHAR C : Value)
		{
			if (!((C >= TEXT('0') && C <= TEXT('9')) || (C >= TEXT('a') && C <= TEXT('f'))))
			{
				return false;
			}
		}
		return true;
	}

	// Splits "00-<32 hex>-<16 hex>-01"; false when the shape is wrong.
	bool ParseTraceParent(const FString& Value, FString& OutTraceId, FString& OutSpanId)
	{
		TArray<FString> Parts;
		Value.ParseIntoArray(Parts, TEXT("-"), false);
		if (Parts.Num() != 4 || Parts[0] != TEXT("00") || Parts[3] != TEXT("01"))
		{
			return false;
		}
		OutTraceId = Parts[1];
		OutSpanId = Parts[2];
		return IsLowerHex(OutTraceId, 32) && IsLowerHex(OutSpanId, 16);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkEnumCastTest, "MMO.Api.TurboLink.EnumCast",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
bool FMMOApiTurboLinkEnumCastTest::RunTest(const FString& Parameters)
{
	TestTrue(TEXT("known value"), TurboLinkEnumCast<EGrpcServiceState>(3) == EGrpcServiceState::Ready);
	TestTrue(TEXT("zero"), TurboLinkEnumCast<EGrpcServiceState>(0) == EGrpcServiceState::NotCreate);
	TestTrue(TEXT("unknown value maps to 0"), TurboLinkEnumCast<EGrpcServiceState>(42) == EGrpcServiceState::NotCreate);
	TestTrue(TEXT("out of uint8 range maps to 0"), TurboLinkEnumCast<EGrpcServiceState>(256 + 3) == EGrpcServiceState::NotCreate);
	TestTrue(TEXT("negative maps to 0"), TurboLinkEnumCast<EGrpcServiceState>(-1) == EGrpcServiceState::NotCreate);
	return true;
}

// The game server applies a batch without a check of the wearer whenever nothing is equipped.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkOptionalMessageTest, "MMO.Api.TurboLink.OptionalMessage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
bool FMMOApiTurboLinkOptionalMessageTest::RunTest(const FString& Parameters)
{
	FGrpcMmoInventoryV1ApplyOps Batch;
	Batch.Seq = 7;

	::mmo::inventory::v1::ApplyOps Sent;
	TURBOLINK_TO_GRPC(&Batch, &Sent);
	TestFalse(TEXT("an absent message is not sent"), Sent.has_equip_check());
	TestEqual(TEXT("the other fields are sent"), static_cast<int64>(Sent.seq()), static_cast<int64>(7));

	FGrpcMmoInventoryV1ApplyOps Received;
	Received.EquipCheck = MakeShared<FGrpcMmoInventoryV1EquipCheck>();
	GRPC_TO_TURBOLINK(&Sent, &Received);
	TestFalse(TEXT("an absent message is received as null"), Received.EquipCheck.IsValid());

	Batch.EquipCheck = MakeShared<FGrpcMmoInventoryV1EquipCheck>();
	Batch.EquipCheck->RulesVersion = 3;
	Sent.Clear();
	TURBOLINK_TO_GRPC(&Batch, &Sent);
	TestTrue(TEXT("a set message is sent"), Sent.has_equip_check());
	TestEqual(TEXT("with its fields"), static_cast<int32>(Sent.equip_check().rules_version()), 3);
	GRPC_TO_TURBOLINK(&Sent, &Received);
	if (TestTrue(TEXT("a set message is received"), Received.EquipCheck.IsValid()))
	{
		TestEqual(TEXT("with its fields"), static_cast<int32>(Received.EquipCheck->RulesVersion), 3);
	}

	// The case of a oneof is sent even when its message was never made.
	FGrpcMmoInventoryV1OpenInventorySessionRequest Frame;
	Frame.Message.MessageCase = EGrpcMmoInventoryV1OpenInventorySessionRequestMessage::ApplyOps;
	::mmo::inventory::v1::OpenInventorySessionRequest Request;
	TURBOLINK_TO_GRPC(&Frame, &Request);
	TestTrue(TEXT("a oneof case without a message is sent empty"), Request.has_apply_ops());
	return true;
}

// "Never asked" is not "no": the player's answer about performance data is absent until there is one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkOptionalFieldTest, "MMO.Api.TurboLink.OptionalField",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
bool FMMOApiTurboLinkOptionalFieldTest::RunTest(const FString& Parameters)
{
	struct FCase
	{
		const TCHAR* Name;
		bool bHas;
		bool bValue;
	};
	for (const FCase& Case : { FCase{ TEXT("absent"), false, false }, FCase{ TEXT("false"), true, false }, FCase{ TEXT("true"), true, true } })
	{
		FGrpcMmoIdentityV1PrivacyChoices Choices;
		TestFalse(TEXT("absent by default"), Choices.bHasClientDiagnostics);
		Choices.bHasClientDiagnostics = Case.bHas;
		Choices.ClientDiagnostics = Case.bValue;

		::mmo::identity::v1::PrivacyChoices Sent;
		TURBOLINK_TO_GRPC(&Choices, &Sent);
		TestEqual(FString::Printf(TEXT("%s: sent"), Case.Name), Sent.has_client_diagnostics(), Case.bHas);
		TestEqual(FString::Printf(TEXT("%s: value sent"), Case.Name), Sent.client_diagnostics(), Case.bValue);

		// The opposite before, so that a field left alone shows.
		FGrpcMmoIdentityV1PrivacyChoices Received;
		Received.bHasClientDiagnostics = !Case.bHas;
		Received.ClientDiagnostics = !Case.bValue;
		GRPC_TO_TURBOLINK(&Sent, &Received);
		TestEqual(FString::Printf(TEXT("%s: received"), Case.Name), Received.bHasClientDiagnostics, Case.bHas);
		TestEqual(FString::Printf(TEXT("%s: value received"), Case.Name), Received.ClientDiagnostics, Case.bValue);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkEmptyMessageTest, "MMO.Api.TurboLink.EmptyMessage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
/** Nobody asked for what an empty message can mean, such as "no buffs any more". */
bool FMMOApiTurboLinkEmptyMessageTest::RunTest(const FString& Parameters)
{
	FGrpcMmoCharacterV1RecordProgressRequest Request;
	::mmo::character::v1::RecordProgressRequest Sent;
	TURBOLINK_TO_GRPC(&Request, &Sent);
	TestTrue(TEXT("nothing set, nothing sent"), !Sent.has_vitals() && !Sent.has_buffs() && !Sent.has_public_look());

	Request.bHasBuffs = true;
	Request.Vitals.Health = 5;
	Sent.Clear();
	TURBOLINK_TO_GRPC(&Request, &Sent);
	TestTrue(TEXT("empty on purpose, or with something in it"), Sent.has_buffs() && Sent.vitals().health() == 5 && !Sent.has_public_look());

	Request.Buffs.Buffs.AddDefaulted_GetRef().RemainingMs = 1000;
	Request.Buffs.Buffs.AddDefaulted_GetRef().ExpireTime.Seconds = 1000;
	Sent.Clear();
	TURBOLINK_TO_GRPC(&Request, &Sent);
	TestTrue(TEXT("a time that was not set does not become 1970"), Sent.buffs().buffs_size() == 2 && !Sent.buffs().buffs(0).has_expire_time() && Sent.buffs().buffs(1).has_expire_time());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkTracingTest, "MMO.Api.TurboLink.Tracing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
bool FMMOApiTurboLinkTracingTest::RunTest(const FString& Parameters)
{
	using namespace TurboLinkGrpcTestsDetail;

	const FString IdA = TurboLinkTracing::NewRequestId();
	const FString IdB = TurboLinkTracing::NewRequestId();
	TestTrue(TEXT("request id is 32 lower-case hex"), IsLowerHex(IdA, 32));
	TestNotEqual(TEXT("request ids differ"), IdA, IdB);

	if (!GetDefault<UTurboLinkGrpcConfig>()->bInjectTraceContext)
	{
		TestTrue(TEXT("no traceparent when injection is off"), TurboLinkTracing::MakeTraceParentForCurrentScope().IsEmpty());
		return true;
	}

	TestTrue(TEXT("no trace id outside a scope"), TurboLinkTracing::GetCurrentTraceId().IsEmpty());

	FString OuterTrace, Span1, Span2, Unused;
	{
		FGrpcTraceScope Scope;
		TestTrue(TEXT("scope trace id is 32 hex"), IsLowerHex(Scope.GetTraceId(), 32));

		const FString First = TurboLinkTracing::MakeTraceParentForCurrentScope();
		const FString Second = TurboLinkTracing::MakeTraceParentForCurrentScope();
		FString Trace1, Trace2;
		TestTrue(TEXT("traceparent shape"), ParseTraceParent(First, Trace1, Span1));
		TestTrue(TEXT("traceparent shape (2)"), ParseTraceParent(Second, Trace2, Span2));
		TestEqual(TEXT("calls in one scope share the trace"), Trace1, Scope.GetTraceId());
		TestEqual(TEXT("calls in one scope share the trace (2)"), Trace2, Scope.GetTraceId());
		TestNotEqual(TEXT("each call has its own span"), Span1, Span2);
		OuterTrace = Scope.GetTraceId();

		{
			const FString Joined = TEXT("0123456789abcdef0123456789abcdef");
			FGrpcTraceScope Inner(Joined);
			FString InnerTrace;
			TestTrue(TEXT("inner traceparent shape"), ParseTraceParent(TurboLinkTracing::MakeTraceParentForCurrentScope(), InnerTrace, Unused));
			TestEqual(TEXT("innermost scope wins"), InnerTrace, Joined);
		}
		TestEqual(TEXT("outer scope restored"), TurboLinkTracing::GetCurrentTraceId(), OuterTrace);
	}
	TestTrue(TEXT("scope ended"), TurboLinkTracing::GetCurrentTraceId().IsEmpty());

	FString Lone1, Lone2;
	ParseTraceParent(TurboLinkTracing::MakeTraceParentForCurrentScope(), Lone1, Unused);
	ParseTraceParent(TurboLinkTracing::MakeTraceParentForCurrentScope(), Lone2, Unused);
	TestNotEqual(TEXT("calls outside a scope start new traces"), Lone1, Lone2);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkServiceConfigTest, "MMO.Api.TurboLink.ServiceConfig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
bool FMMOApiTurboLinkServiceConfigTest::RunTest(const FString& Parameters)
{
	const UTurboLinkGrpcConfig* Config = GetDefault<UTurboLinkGrpcConfig>();
	TSharedRef<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe> Runtime = MakeShared<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe>();

	const FString Json(UTF8_TO_TCHAR(Runtime->BuildServiceConfigJson(TEXT("CatalogService")).c_str()));
	TestTrue(TEXT("has a load-balancing config"), Json.StartsWith(TEXT("{\"loadBalancingConfig\":[{")));
	TestTrue(TEXT("is a JSON object"), Json.EndsWith(TEXT("}")));

	if (!Config->EnableRetries || Config->RetryPolicy.MaxAttempts <= 1)
	{
		TestFalse(TEXT("no retry policy when retries are off"), Json.Contains(TEXT("retryPolicy")));
		return true;
	}

	// A table without these methods means the generated code changed; the assertions below then
	// say which one.
	TestTrue(TEXT("retry policy present"), Json.Contains(TEXT("\"retryPolicy\":{")));
	TestTrue(TEXT("retry throttling present"), Json.Contains(TEXT("\"retryThrottling\"")));
	TestTrue(TEXT("idempotent Get is retried"),
		Json.Contains(TEXT("{\"service\":\"mmo.catalog.v1.CatalogService\",\"method\":\"GetItemTemplate\"}")));
	TestTrue(TEXT("idempotent BatchGet is retried"),
		Json.Contains(TEXT("{\"service\":\"mmo.catalog.v1.CatalogService\",\"method\":\"BatchGetItemTemplates\"}")));
	TestFalse(TEXT("CreateCharacter is not retried"),
		Json.Contains(TEXT("{\"service\":\"mmo.character.v1.CharacterService\",\"method\":\"CreateCharacter\"}")));
	TestFalse(TEXT("DeleteCharacter is not retried"),
		Json.Contains(TEXT("\"method\":\"DeleteCharacter\"")));

	for (const FTurboLinkMethodInfo& Method : TurboLinkMethodTable::GetMethods())
	{
		if (Method.Kind != ETurboLinkMethodKind::Unary)
		{
			const FString Entry = FString::Printf(TEXT("{\"service\":\"%s\",\"method\":\"%s\"}"),
				UTF8_TO_TCHAR(Method.ProtoService), UTF8_TO_TCHAR(Method.Method));
			TestFalse(*FString::Printf(TEXT("stream %s is never retried"), *Entry), Json.Contains(Entry));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMMOApiTurboLinkAudienceTest, "MMO.Api.TurboLink.Audience",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::EngineFilter)
bool FMMOApiTurboLinkAudienceTest::RunTest(const FString& Parameters)
{
	TestTrue(TEXT("player"), TurboLinkMethodTable::GetServiceAudience(TEXT("CatalogService")) == ETurboLinkServiceAudience::Player);
	TestTrue(TEXT("game server"), TurboLinkMethodTable::GetServiceAudience(TEXT("CharacterGameServerService")) == ETurboLinkServiceAudience::GameServer);
	TestTrue(TEXT("admin"), TurboLinkMethodTable::GetServiceAudience(TEXT("CharacterAdminService")) == ETurboLinkServiceAudience::Admin);
	// Case-sensitive: "LiveopsService" is a player service, not an "...OpsService".
	TestTrue(TEXT("liveops is player"), TurboLinkMethodTable::GetServiceAudience(TEXT("LiveopsService")) == ETurboLinkServiceAudience::Player);

	// The generated table agrees with the naming rule.
	for (const FTurboLinkMethodInfo& Method : TurboLinkMethodTable::GetMethods())
	{
		TestTrue(*FString::Printf(TEXT("audience of %s"), UTF8_TO_TCHAR(Method.TurboLinkService)),
			TurboLinkMethodTable::GetServiceAudience(UTF8_TO_TCHAR(Method.TurboLinkService)) == Method.Audience);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
