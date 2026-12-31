#pragma once

#include "FogOfWarMassBinding.h"

#if FOW_HAS_MASSBATTLE_TRACE
#include "Fragments/Communication.h"
#include "Fragments/FieldTrace.h"
#include "MassEntityManager.h"

namespace FogOfWarVision
{
	// Look up once per source. Keep a disabled sector as geometry only if no active one publishes on this band.
	inline const FFieldTrace* FindField(const FMassEntityManager& Manager, FMassEntityHandle Entity, int32 FieldIndex)
	{
		if (FieldIndex <= 0 || !Manager.IsEntityActive(Entity)) return nullptr;
		const auto* Fields = Manager.GetFragmentDataPtr<FFieldTraces>(Entity);
		if (!Fields) return nullptr;

		const FFieldTrace* Disabled = nullptr;
		TOptional<int32> Band;
		for (const auto& Trace : Fields->Traces)
		{
			if (Trace.bRequireSharedDetection) continue;
			if (Trace.bUseCommunicationBand && !Band.IsSet())
			{
				const auto* Radio = Manager.GetFragmentDataPtr<FCommunication>(Entity);
				Band = Radio ? Radio->FieldIndex : 1;
			}
			if (Trace.ResolveFieldIndex(Band.Get(1)) != FieldIndex) continue;
			if (Trace.bEnable) return &Trace;
			if (!Disabled) Disabled = &Trace;
		}
		return Disabled;
	}

	inline float FieldRadius(const FFieldTrace& Trace, float Fallback)
	{
		const float Radius = Trace.SectorTrace.Common.TraceRadius;
		return Trace.Mode == ETraceMode::ByQuery && Radius > 0.f ? Radius : Fallback;
	}

	inline float FieldAngle(const FFieldTrace& Trace, float Fallback)
	{
		const float Angle = Trace.SectorTrace.Common.TraceAngle;
		return Trace.Mode == ETraceMode::ByQuery && Angle > 0.f ? Angle : Fallback;
	}
}
#endif
