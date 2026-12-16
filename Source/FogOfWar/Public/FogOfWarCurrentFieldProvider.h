// Copyright Winyunq, 2025. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

/// @file FogOfWarCurrentFieldProvider.h
/// @brief “当前显示场域”提供者的注册点：FogOfWar 不反向依赖 MassBattleSystem，
///        由外部（本工程为 MassBattleSystem 启动时）把 UMassBattleGlobalVarFunctionLibrary::GetCurrentField 注册进来。

DECLARE_DELEGATE_RetVal_OneParam(int32, FFogOfWarGetCurrentFieldDelegate, const UObject* /* WorldContextObject */);

/**
 * @class FFogOfWarCurrentFieldProvider
 * @brief 当前观察场域（0 = 物理域，1..N = FFieldTraces.Traces[Field-1]）查询注册点。
 */
struct FOGOFWAR_API FFogOfWarCurrentFieldProvider
{
	static void Set(const FFogOfWarGetCurrentFieldDelegate& InDelegate);
	static void Reset();
	static bool IsRegistered();

	/** 未注册时返回 0（物理域），保证旧行为不变。 */
	static int32 GetCurrentField(const UObject* WorldContextObject);
};
