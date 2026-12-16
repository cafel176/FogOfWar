// Copyright Winyunq, 2025. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

/// @file FogOfWarFieldColorProvider.h
/// @brief “当前场域雾色”提供者的注册点：FogOfWar 不反向依赖 MassBattleSystem，
///        由外部（本工程为 MassBattleSystem 启动时）把 UMassBattleGlobalVarFunctionLibrary::GetFieldColor 注册进来。

DECLARE_DELEGATE_RetVal_TwoParams(FLinearColor, FFogOfWarGetFieldColorDelegate, const UObject* /* WorldContextObject */, int32 /* FieldIndex */);

/**
 * @class FFogOfWarFieldColorProvider
 * @brief 场域序号 → 战争迷雾颜色（FFieldInfo::PreviewColor）查询注册点。
 */
struct FOGOFWAR_API FFogOfWarFieldColorProvider
{
	static void Set(const FFogOfWarGetFieldColorDelegate& InDelegate);
	static void Reset();
	static bool IsRegistered();

	/** 未注册或场域不存在时返回白色（保持中性雾色）。 */
	static FLinearColor GetFieldColor(const UObject* WorldContextObject, int32 FieldIndex);
};
