// Copyright Winyunq, 2025. All Rights Reserved.

#include "FogOfWarFieldColorProvider.h"
#include "HAL/CriticalSection.h"

namespace
{
	FCriticalSection GFieldColorLock;
	FFogOfWarGetFieldColorDelegate GGetFieldColor;
}

void FFogOfWarFieldColorProvider::Set(const FFogOfWarGetFieldColorDelegate& InDelegate)
{
	FScopeLock Lock(&GFieldColorLock);
	GGetFieldColor = InDelegate;
}

void FFogOfWarFieldColorProvider::Reset()
{
	FScopeLock Lock(&GFieldColorLock);
	GGetFieldColor.Unbind();
}

bool FFogOfWarFieldColorProvider::IsRegistered()
{
	FFogOfWarGetFieldColorDelegate Delegate;
	{
		FScopeLock Lock(&GFieldColorLock);
		Delegate = GGetFieldColor;
	}
	return Delegate.IsBound();
}

FLinearColor FFogOfWarFieldColorProvider::GetFieldColor(const UObject* WorldContextObject, int32 FieldIndex)
{
	FFogOfWarGetFieldColorDelegate Delegate;
	{
		FScopeLock Lock(&GFieldColorLock);
		Delegate = GGetFieldColor;
	}
	return Delegate.IsBound() ? Delegate.Execute(WorldContextObject, FieldIndex) : FLinearColor::White;
}
