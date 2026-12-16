// Copyright Winyunq, 2025. All Rights Reserved.

#include "FogOfWarCurrentFieldProvider.h"
#include "HAL/CriticalSection.h"

namespace
{
	FCriticalSection GCurrentFieldLock;
	FFogOfWarGetCurrentFieldDelegate GGetCurrentField;
}

void FFogOfWarCurrentFieldProvider::Set(const FFogOfWarGetCurrentFieldDelegate& InDelegate)
{
	FScopeLock Lock(&GCurrentFieldLock);
	GGetCurrentField = InDelegate;
}

void FFogOfWarCurrentFieldProvider::Reset()
{
	FScopeLock Lock(&GCurrentFieldLock);
	GGetCurrentField.Unbind();
}

bool FFogOfWarCurrentFieldProvider::IsRegistered()
{
	FFogOfWarGetCurrentFieldDelegate Delegate;
	{
		FScopeLock Lock(&GCurrentFieldLock);
		Delegate = GGetCurrentField;
	}
	return Delegate.IsBound();
}

int32 FFogOfWarCurrentFieldProvider::GetCurrentField(const UObject* WorldContextObject)
{
	FFogOfWarGetCurrentFieldDelegate Delegate;
	{
		FScopeLock Lock(&GCurrentFieldLock);
		Delegate = GGetCurrentField;
	}
	return Delegate.IsBound() ? Delegate.Execute(WorldContextObject) : 0;
}
