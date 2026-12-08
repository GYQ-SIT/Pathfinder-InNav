#pragma once

#include "CoreMinimal.h"
#include "InteriorTypes.h"
#include "Dom/JsonObject.h"

// Access determines whether a person can enter. Transit separately determines whether a
// public room can be an intermediate passageway. Endpoint-only rooms still permit arrivals.
namespace RoomTransit
{
	inline bool Allows(ERoomTransitPolicy Policy, const FString& Type)
	{
		if (Policy == ERoomTransitPolicy::Allow) return true;
		if (Policy != ERoomTransitPolicy::Automatic) return false;
		const FString Value = Type.TrimStartAndEnd();
		return Value.Equals(TEXT("Corridor"), ESearchCase::IgnoreCase)
			|| Value.Equals(TEXT("Lift lobby"), ESearchCase::IgnoreCase)
			|| Value.Equals(TEXT("Study area"), ESearchCase::IgnoreCase);
	}
	inline ERoomTransitPolicy Read(const TSharedPtr<FJsonObject>& Object)
	{
		if (!Object || !Object->HasField(TEXT("allowTransit"))) return ERoomTransitPolicy::Automatic;
		bool Allowed = false;
		return Object->HasTypedField<EJson::Boolean>(TEXT("allowTransit")) && Object->TryGetBoolField(TEXT("allowTransit"), Allowed) && Allowed ? ERoomTransitPolicy::Allow : ERoomTransitPolicy::EndpointOnly;
	}
	inline FString Label(ERoomTransitPolicy Policy)
	{
		return Policy == ERoomTransitPolicy::Allow ? TEXT("Allow through travel")
			: Policy == ERoomTransitPolicy::EndpointOnly ? TEXT("Start or destination only") : TEXT("By room type");
	}
	inline ERoomTransitPolicy FromLabel(const FString& Value)
	{
		return Value == Label(ERoomTransitPolicy::Allow) ? ERoomTransitPolicy::Allow
			: Value == Label(ERoomTransitPolicy::EndpointOnly) ? ERoomTransitPolicy::EndpointOnly : ERoomTransitPolicy::Automatic;
	}
}
