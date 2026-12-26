// Copyright Winyunq, 2025. All Rights Reserved.

#include "FogOfWar.h"

#include "FogOfWarCanDrawFogProvider.h"
#include "FogOfWarExploredLayerProvider.h"
#include "FogOfWarMassBinding.h"
#include "FogOfWarCurrentFieldProvider.h"
#include "FogOfWarFieldColorProvider.h"
#include "Weather/MassBattleWeatherSubsystem.h"
#include "FogOfWarVisionRadius.h"
#if FOW_HAS_MASSBATTLE_TRACE
#include "Fragments/FieldTrace.h"
#include "Fragments/Communication.h"
#endif
#include "Camera/CameraTypes.h"
#include "Camera/PlayerCameraManager.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
// 视野场对外发布的通道（声明在 MassBattle 里，因为它是依赖链的最底层，见该头文件说明）。
#include "Fog/MassBattleFogVisibilityProvider.h"
#include "GameFramework/PlayerController.h"
#include "MassEntitySubsystem.h"
#include "SceneFog/FogOfWarSceneViewExtension.h"
#include "SceneViewExtension.h"
#include "Subsystems/MassBattleHashGridSubsystem.h"
#include "Subsystems/MinimapDataSubsystem.h"
#include "FogOfWarViewingTeamProvider.h"
#include "HAL/PlatformTime.h"
#include "HAL/IConsoleManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

DEFINE_LOG_CATEGORY(LogFogOfWar);

DECLARE_STATS_GROUP(TEXT("FogOfWar"), STATGROUP_FogOfWar, STATCAT_Advanced);

namespace Names
{
	const TCHAR* ScenePerformanceCsvRelativePath = TEXT("Logs/FogOfWar_ScenePerf.csv");

	// 旧后处理材质路线的全部材质参数名（FOW_*）与那张视野源纹理，已随材质一起删除：
	// 场景雾现在由 FFogOfWarSceneViewExtension 的三趟 pass 实现（世界空间散射 + R8G8 打包 + 合成），
	// 参数只有 C++ 属性这一个真值源，不再存在"材质资产里的默认值"与"C++ 每帧推送的值"
	// 两份可能分叉的契约（FOW_FogEdgeWidth 先前就是这样被漏掉的）。
}

namespace
{
	/**
	 * 视野场纹素数的每轴上限：约束场纹理的内存与散射遍历量。
	 * 地图范围异常大（或没配到真实地图范围、落到缺省 WorldGridSize）时按比例放大纹素边长，
	 * 而不是无限增大分辨率 —— 场变粗只是雾边变块状，而场爆表是直接分配失败。
	 */
	constexpr int32 VisionFieldMaxTexelsPerAxis = 2048;

	TAutoConsoleVariable<int32> CVarBandOverlay(
		TEXT("r.FogOfWar.BandOverlay"), 2,
		TEXT("Positive fields: 0 legacy fog, 1 static contours, 2 adaptive band patterns."));

	/**
	 * 由世界矩形与期望纹素边长算出视野场几何（本文件唯一实现）。
	 *
	 * 两轴共用一个缩放因子：分别 clamp 会让 X/Y 的纹素边长不一致，而着色器里的距离判定用的是
	 * 单一 FieldTexelSizeCm，非均匀的场会把视野圆算成椭圆。
	 * 纹素边长放大后重新按"世界尺寸 / 纹素边长"取整，保证场仍然铺满整个地图矩形
	 * （若直接沿用期望边长，被截断的场只会覆盖地图的一角）。
	 */
	FFogOfWarSceneVisionField ComputeSceneFogVisionField(
		const FVector2D& InWorldMin,
		const FVector2D& InWorldSize,
		float InDesiredTexelSizeCm)
	{
		FFogOfWarSceneVisionField Field;
		Field.WorldMin = InWorldMin;
		Field.WorldSize = InWorldSize;

		if (InWorldSize.X <= 0.0f || InWorldSize.Y <= 0.0f)
		{
			// 地图范围未知：交出一个无效几何，渲染侧据此完全不注入 pass（雾消失），
			// 而不是按 1×1 的场把整屏判成“从未探索”。
			return Field;
		}

		const float SafeDesiredTexelSizeCm = FMath::Max(InDesiredTexelSizeCm, 1.0f);
		const float DesiredX = InWorldSize.X / SafeDesiredTexelSizeCm;
		const float DesiredY = InWorldSize.Y / SafeDesiredTexelSizeCm;
		const float MaxDesired = FMath::Max(DesiredX, DesiredY);
		const float UniformScale = (MaxDesired > static_cast<float>(VisionFieldMaxTexelsPerAxis))
			? (static_cast<float>(VisionFieldMaxTexelsPerAxis) / MaxDesired)
			: 1.0f;

		Field.TexelSizeCm = SafeDesiredTexelSizeCm / UniformScale;
		Field.TexelCount = FIntPoint(
			FMath::Max(1, FMath::CeilToInt(static_cast<float>(InWorldSize.X) / Field.TexelSizeCm)),
			FMath::Max(1, FMath::CeilToInt(static_cast<float>(InWorldSize.Y) / Field.TexelSizeCm)));
		return Field;
	}

	/**
	 * 圆盘包含判定：InA 的圆盘是否完全落在 InB 的圆盘之内（等价于 dist(A,B) + rA <= rB）。
	 *
	 * 为什么删掉被包含的源是严格等价的：散射场取的是所有源的覆盖率最大值（整数原子取最大），A 若能揭开某个纹素，
	 * 则覆盖该纹素的 B 一定能揭开它、且覆盖率不低于 A。所以这是集合等价，不是近似 —— 与视图剔除
	 * 同一性质（精确优化），而不是"看起来差不多"的启发式裁剪。
	 *
	 * 入参约定：x/y 为世界 XY，z 为生效揭雾半径（已含 SceneGpuVisionSourceRadiusPadding），w 未用。
	 * 注意：等半径的两个源只有在完全同心（含同一位置重复出现的源）时才会互相判定为包含。
	 */
	bool IsDiscContainedIn(const FVector4f& InA, const FVector4f& InB)
	{
		const float RadiusDelta = InB.Z - InA.Z;
		if (RadiusDelta < 0.0f)
		{
			return false;
		}

		// 半径差就是圆心距的上界：先按轴各比一次，绝大多数源对在这里就被滤掉，不必开方，也不必算距离平方。
		const float DeltaX = InA.X - InB.X;
		if (FMath::Abs(DeltaX) > RadiusDelta)
		{
			return false;
		}

		const float DeltaY = InA.Y - InB.Y;
		if (FMath::Abs(DeltaY) > RadiusDelta)
		{
			return false;
		}

		return (DeltaX * DeltaX + DeltaY * DeltaY) <= (RadiusDelta * RadiusDelta);
	}

	/**
	 * 视野扇形解析（全插件唯一实现）：给出该 Agent 的揭雾扇形中轴与半角余弦。
	 *
	 * 返回 true = 需要按扇形裁剪（张角 ∈ (0, 360) 且能定位朝向）；false = 全向。
	 * 调用方在 false 时写"全向哨兵"（HalfAngleCos >= 1），下游据此整段跳过方向判定，
	 * 行为与旧的圆形揭雾逐字一致。
	 *
	 * 三个"退化即全向"的分支，理由各不相同：
	 *  ① 没有视野碎片 → 该实体根本不是视野源，由半径侧的同一个函数统一否掉，这里只管形状；
	 *  ② 张角 >= 360（或 <= 0）→ 张角语义上就是"全向"，不是缺失；
	 *  ③ 张角是扇形、但拿不到 FRotating（或方向为零）→ **宁可多揭也不要漏揭**：朝向缺失时
	 *     按全向处理，最坏是"雾少遮了一块"，而按 +X 处理会让单位的视野整块转到错误方向 ——
	 *     前者是保守的视觉误差，后者是把可见区域指错，代价不对等。
	 *
	 * 为什么朝向在这里现取、不缓存进 fragment：朝向每帧都在变（FRotating 由移动/朝向处理器写），
	 * 缓存进碎片等于引入一份注定过期的影子真值。张角则相反 —— 它来自索敌配置，由
	 * UMassBattleFogOfWarBootstrapProcessor 一次性写进 FMassVisionFragment::SightAngleDegrees。
	 *
	 * @param InVisionFragment 调用方已经取到的视野碎片（**不在这里重复取**：两条收集链都在
	 *                         每 Agent 的热路径上，多一次 GetFragmentDataPtr 就是一次多余的
	 *                         实体→块解析；传 nullptr 表示"没有视野碎片"，直接判全向）。
	 * @param OutForwardDir    扇形中轴（世界 XY 单位向量）；仅在返回 true 时有效。
	 * @param OutHalfAngleCos  cos(张角 / 2)；仅在返回 true 时有效。
	 */
	bool TryResolveVisionSectorFromAngle(
		float InSightAngleDegrees,
		const FMassEntityManager& InEntityManager,
		const FMassEntityHandle InEntity,
		FVector2D& OutForwardDir,
		float& OutHalfAngleCos)
	{
		if (!(InSightAngleDegrees > 0.0f) || InSightAngleDegrees >= 360.0f)
		{
			return false;
		}

		// 朝向：必须**真的拿到**才敢按扇形裁剪（见上面 ③）。
		// 拿不到朝向（没有 FOW_ROTATION_FRAGMENT，或方向是零向量）时返回 false 退化成全向 ——
		// 不能"填一个默认 +X 再返回 true"：下游（GPU 着色器 / CPU 逐格内核）看到 cosHalfAngle < 1
		// 就会照做扇形裁剪，方向错 = 结果错，而且没有任何日志会提示。
		FVector2D Forward = FVector2D::ZeroVector;
		bool bHasForward = false;
#if FOW_HAS_MASSBATTLE_ROTATION
		if (const FOW_ROTATION_FRAGMENT* Rotation = InEntityManager.GetFragmentDataPtr<FOW_ROTATION_FRAGMENT>(InEntity))
		{
			const FVector RotationDir = FVector(FOW_GET_ROTATION_DIRECTION(*Rotation));
			if (RotationDir.SizeSquared2D() > KINDA_SMALL_NUMBER)
			{
				const FVector Normalized = RotationDir.GetSafeNormal2D();
				Forward = FVector2D(Normalized.X, Normalized.Y);
				bHasForward = true;
			}
		}
#endif

		if (!bHasForward)
		{
			return false;
		}

		OutForwardDir = Forward;
		OutHalfAngleCos = FMath::Cos(FMath::DegreesToRadians(InSightAngleDegrees * 0.5f));
		return true;
	}

	bool TryGetVisionSector(
		const FMassVisionFragment* InVisionFragment,
		const FMassEntityManager& InEntityManager,
		const FMassEntityHandle InEntity,
		FVector2D& OutForwardDir,
		float& OutHalfAngleCos)
	{
		if (!InVisionFragment)
		{
			return false;
		}
		return TryResolveVisionSectorFromAngle(
			InVisionFragment->SightAngleDegrees,
			InEntityManager,
			InEntity,
			OutForwardDir,
			OutHalfAngleCos);
	}

	/**
	 * 视野源判定（全插件唯一实现）：该 Agent 是否为指定队伍的视野源，并给出生效揭雾半径。
	 * GPU 揭雾收集（UpdateSceneGpuVisionSources）与 CPU 侧逐队收集（CollectVisionSourcesByTeam）
	 * 都调用这里，保证"谁能看见"的规则只有一份，不会在两条链路之间漂移。
	 *
	 * @param InEntityManager   实体管理器。
	 * @param InAgentData       HashGrid 中的 Agent 数据（实体句柄 + 相对格心偏移）。
	 * @param InTeamIndex       队伍下标；INDEX_NONE 表示不按队伍过滤（全场并集）。
	 * @param InRadiusPaddingCm 生效半径余量（AFogOfWar::SceneGpuVisionSourceRadiusPadding）。
	 * @param OutRadiusCm       输出：生效揭雾半径 = SightRadius + 余量。
	 * @param OutTeamIndex      可选输出：该 Agent 的队伍下标（无队伍碎片时为 INDEX_NONE）。
	 * @param OutSightRadiusCm  可选输出：未加余量的原始视距（= FMassVisionFragment::SightRadius）。
	 *                          给需要"当前可见性判定"的消费者用：可见性必须按真实视距算，
	 *                          含渲染余量的半径只适合描述"被揭开的画面范围"。
	 * @param OutForwardDir     可选输出：扇形中轴（世界 XY 单位向量）。
	 * @param OutHalfAngleCos   可选输出：cos(张角 / 2)；**>= 1 表示全向**（哨兵值，见 FFogVisionSource）。
	 *                          两个扇形输出必须**成对请求**：只有请求了才多读一次朝向碎片 ——
	 *                          渲染热路径在不需要扇形时（例如将来某条只关心半径的消费者）
	 *                          不会为此付出朝向查询的代价。
	 * @param OutMaxLastCommandAge 可选输出：该视野源所属场域的 FFieldTrace::MaxLastCommandAge
	 *                          （物理链恒为 0 = 不限制；场域链取匹配到的 FFieldTrace 配置）。
	 * @return 是否为有效视野源。
	 */
	bool TryGetVisionSourceRadius(
		const FMassEntityManager& InEntityManager,
		const FAgentGridData& InAgentData,
		int32 InTeamIndex,
		float InRadiusPaddingCm,
		float& OutRadiusCm,
		int32* OutTeamIndex = nullptr,
		float* OutSightRadiusCm = nullptr,
		FVector2D* OutForwardDir = nullptr,
		float* OutHalfAngleCos = nullptr,
		float* OutMaxLastCommandAge = nullptr)
	{
		if (OutMaxLastCommandAge)
		{
			// 物理视野链（FTrace / FMassVisionFragment）不受 MaxLastCommandAge 限制。
			*OutMaxLastCommandAge = 0.0f;
		}

		if (!InEntityManager.IsEntityActive(InAgentData.EntityHandle))
		{
			return false;
		}

		// ① 必须有视野碎片，且视距为正（SightRadius <= 0 视为不揭雾）。
		const FMassVisionFragment* VisionFragment = InEntityManager.GetFragmentDataPtr<FMassVisionFragment>(InAgentData.EntityHandle);
		if (!VisionFragment || VisionFragment->SightRadius <= 0.0f)
		{
			return false;
		}

		// ② 队伍过滤：FTeam::index 与“观察队伍提供者”给出的下标同口径
		//    （FFogOfWarViewingTeamProvider，本工程注册的是 UMassBattleGlobalVarFunctionLibrary::GetTeam）。
		//    需要过滤或需要回传队伍下标时才读队伍碎片，避免给 GPU 那条热路径增加无谓开销。
		if (InTeamIndex != INDEX_NONE || OutTeamIndex != nullptr)
		{
			const FOW_TEAM_FRAGMENT* TeamFragment = InEntityManager.GetFragmentDataPtr<FOW_TEAM_FRAGMENT>(InAgentData.EntityHandle);
			const int32 AgentTeamIndex = TeamFragment ? FOW_GET_TEAM_INDEX(*TeamFragment) : INDEX_NONE;

			if (OutTeamIndex)
			{
				*OutTeamIndex = AgentTeamIndex;
			}
			if (InTeamIndex != INDEX_NONE && AgentTeamIndex != InTeamIndex)
			{
				return false;
			}
		}

		// ③ 生效半径 = 单体视距 + 场景揭雾余量（与交给 GPU 的口径一致，避免探索层比画面小一圈）。
		//    原始视距单独回传：可见性判定要用它（见参数说明），此处不做任何加工，两个口径同源同一碎片。
		float SightRadius = VisionFragment->SightRadius;
		if (const auto* Weather = UMassBattleWeatherSubsystem::Get(InEntityManager.GetWorld()))
		{
			if (const auto* Effect = Weather->FindEffect(InAgentData.EntityHandle))
			{
				SightRadius *= Effect->Sight;
			}
		}
		OutRadiusCm = SightRadius + InRadiusPaddingCm;
		if (OutSightRadiusCm)
		{
			*OutSightRadiusCm = SightRadius;
		}

		// ④ 揭雾形状（扇形 / 全向）—— 与半径同源同一碎片，解析逻辑见 TryGetVisionSector。
		//    哨兵约定：非扇形（含没有视野碎片、张角 >= 360）写 cosHalfAngle = 2（> 1），
		//    消费方据此整段跳过方向判定；朝向字段写成 +X 只是为了有个确定值，全向时它不被读。
		if (OutForwardDir || OutHalfAngleCos)
		{
			FVector2D ForwardDir(1.0, 0.0);
			float HalfAngleCos = 2.0f;
			TryGetVisionSector(VisionFragment, InEntityManager, InAgentData.EntityHandle, ForwardDir, HalfAngleCos);

			if (OutForwardDir)
			{
				*OutForwardDir = ForwardDir;
			}
			if (OutHalfAngleCos)
			{
				*OutHalfAngleCos = HalfAngleCos;
			}
		}
		return true;
	}

	/**
	 * 场域链视野源判定：按 FFieldTrace::FieldIndex == InFieldIndex 查找实体 FFieldTraces.Traces 中的场域配置，
	 * 用独立的场域揭雾解析与扇形判据给出视野源。与物理链的 TryGetVisionSourceRadius
	 * 完全分开，后续场域链可以独立演化规则。
	 */
	bool TryGetFieldVisionSourceRadius(
		const FMassEntityManager& InEntityManager,
		const FAgentGridData& InAgentData,
		int32 InFieldIndex,
		int32 InTeamIndex,
		float InRadiusPaddingCm,
		float& OutRadiusCm,
		int32* OutTeamIndex = nullptr,
		float* OutSightRadiusCm = nullptr,
		FVector2D* OutForwardDir = nullptr,
		float* OutHalfAngleCos = nullptr,
		float* OutMaxLastCommandAge = nullptr,
		EMassBattleFogSensor* OutSensor = nullptr)
	{
#if FOW_HAS_MASSBATTLE_TRACE
		// InFieldIndex 是场域编号（= CurrentField），按 FFieldTrace::FieldIndex 匹配。
		if (InFieldIndex <= 0 || !InEntityManager.IsEntityActive(InAgentData.EntityHandle))
		{
			return false;
		}

		const FFieldTraces* FieldTraces = InEntityManager.GetFragmentDataPtr<FFieldTraces>(InAgentData.EntityHandle);
		if (!FieldTraces)
		{
			return false;
		}
		const FFieldTrace* MatchedFieldTrace = nullptr;
		for (const FFieldTrace& Candidate : FieldTraces->Traces)
		{
			// 接收友军探测结果的扇区只限定索敌范围，不能自行揭雾。
			const FCommunication* Radio = Candidate.bUseCommunicationBand
				? InEntityManager.GetFragmentDataPtr<FCommunication>(InAgentData.EntityHandle) : nullptr;
			if (!Candidate.bRequireSharedDetection && Candidate.ResolveFieldIndex(Radio ? Radio->FieldIndex : 1) == InFieldIndex)
			{
				MatchedFieldTrace = &Candidate;
				break;
			}
		}
		if (!MatchedFieldTrace)
		{
			return false;
		}
		if (OutSensor)
		{
			// Keep coverage on the map, but never turn links or disabled scans into enemy sensors.
			*OutSensor = EMassBattleFogSensor::Band;
			if (MatchedFieldTrace->bTraceFriendly || !MatchedFieldTrace->bEnable)
			{
				*OutSensor = EMassBattleFogSensor::LinkCoverage;
			}
			else if (MatchedFieldTrace->bShareDetections || MatchedFieldTrace->MaxLastCommandAge > 0.f)
			{
				*OutSensor = EMassBattleFogSensor::Detector;
			}
		}
		if (OutMaxLastCommandAge)
		{
			// 目标指令新鲜度限制：场域视野源的可见性查询会按这条值过滤目标（物理链不经过这里）。
			// 友军索敌场域不参与敌方目标追踪，其 MaxLastCommandAge 不作用于敌方可见性。
			*OutMaxLastCommandAge = MatchedFieldTrace->bTraceFriendly ? 0.0f : MatchedFieldTrace->MaxLastCommandAge;
		}
		// 与物理链 FTrace 同口径：bEnable 只控制是否执行索敌，不关闭战争迷雾视野。
		// 编辑模式/临时禁用索敌时会把 bEnable 置 false，迷雾仍需按该场域的半径与张角继续显示。

		if (InTeamIndex != INDEX_NONE || OutTeamIndex != nullptr)
		{
			const FOW_TEAM_FRAGMENT* TeamFragment = InEntityManager.GetFragmentDataPtr<FOW_TEAM_FRAGMENT>(InAgentData.EntityHandle);
			const int32 AgentTeamIndex = TeamFragment ? FOW_GET_TEAM_INDEX(*TeamFragment) : INDEX_NONE;
			if (OutTeamIndex)
			{
				*OutTeamIndex = AgentTeamIndex;
			}
			if (InTeamIndex != INDEX_NONE && AgentTeamIndex != InTeamIndex)
			{
				return false;
			}
		}

		const UMinimapDataSubsystem* MinimapSubsystem = UMinimapDataSubsystem::Get();
		const float FallbackRadius = MinimapSubsystem ? MinimapSubsystem->DefaultMassBattleSightRadius : 1024.0f;
		float SightRadius = FogOfWarVision::ResolveFieldSightRadiusCm(
			InEntityManager, InAgentData.EntityHandle, InFieldIndex, FallbackRadius);
		if (const auto* Weather = UMassBattleWeatherSubsystem::Get(InEntityManager.GetWorld()))
		{
			if (const auto* Effect = Weather->FindEffect(InAgentData.EntityHandle))
			{
				SightRadius *= Effect->FieldScale(MatchedFieldTrace->bTraceFriendly);
			}
		}
		if (SightRadius <= 0.0f)
		{
			return false;
		}

		OutRadiusCm = SightRadius + InRadiusPaddingCm;
		if (OutSightRadiusCm)
		{
			*OutSightRadiusCm = SightRadius;
		}

		if (OutForwardDir || OutHalfAngleCos)
		{
			const float SightAngleDegrees = FogOfWarVision::ResolveFieldSightAngleDegrees(
				InEntityManager, InAgentData.EntityHandle, InFieldIndex, 360.0f);

			FVector2D ForwardDir(1.0, 0.0);
			float HalfAngleCos = 2.0f;
			TryResolveVisionSectorFromAngle(
				SightAngleDegrees, InEntityManager, InAgentData.EntityHandle, ForwardDir, HalfAngleCos);

			if (OutForwardDir)
			{
				*OutForwardDir = ForwardDir;
			}
			if (OutHalfAngleCos)
			{
				*OutHalfAngleCos = HalfAngleCos;
			}
		}
		return true;
#else
		(void)InEntityManager; (void)InAgentData; (void)InFieldIndex; (void)InTeamIndex; (void)InRadiusPaddingCm;
		(void)OutRadiusCm; (void)OutTeamIndex; (void)OutSightRadiusCm; (void)OutForwardDir; (void)OutHalfAngleCos; (void)OutMaxLastCommandAge; (void)OutSensor;
		return false;
#endif
	}

	/**
	 * 当前显示场域的统一入口：0 = 物理域（FMassVisionFragment 链），1..N = 场域链。
	 * 每个域只管理自己的视野/显隐，绝不求并集。
	 */
	bool TryGetActiveVisionSource(
		const FMassEntityManager& InEntityManager,
		const FAgentGridData& InAgentData,
		int32 InCurrentField,
		int32 InTeamIndex,
		float InRadiusPaddingCm,
		float& OutRadiusCm,
		int32* OutTeamIndex = nullptr,
		float* OutSightRadiusCm = nullptr,
		FVector2D* OutForwardDir = nullptr,
		float* OutHalfAngleCos = nullptr,
		float* OutMaxLastCommandAge = nullptr,
		EMassBattleFogSensor* OutSensor = nullptr)
	{
		if (InCurrentField <= 0)
		{
			return TryGetVisionSourceRadius(
				InEntityManager, InAgentData, InTeamIndex, InRadiusPaddingCm,
				OutRadiusCm, OutTeamIndex, OutSightRadiusCm, OutForwardDir, OutHalfAngleCos, OutMaxLastCommandAge);
		}
		return TryGetFieldVisionSourceRadius(
			InEntityManager, InAgentData, InCurrentField, InTeamIndex, InRadiusPaddingCm,
			OutRadiusCm, OutTeamIndex, OutSightRadiusCm, OutForwardDir, OutHalfAngleCos, OutMaxLastCommandAge, OutSensor);
	}
}

AFogOfWar::AFogOfWar()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = false;
}

void AFogOfWar::Activate()
{
	if (!ensure(!bActivated))
	{
		return;
	}
	bActivated = true;

	Initialize();

	UMinimapDataSubsystem* MinimapSubsystem = UMinimapDataSubsystem::Get();
	if (MinimapSubsystem)
	{
		MinimapSubsystem->SetVisionGridActive(false);
	}

	// 新的扩展实例没有任何已探索层快照，必须把"上一次采用的版本号"一并作废：
	// Actor 在同一进程里被复用（换图重进 / PIE 重开）时，版本号若沿用旧值，
	// 下面那句"版本没变就不重新取"会让新扩展永远收不到已探索层，灰雾整场不出现。
	SceneFogExploredLayerSourceVersion = INDEX_NONE;

	// 场景雾的 GPU 实现是一个"世界作用域"的 SceneViewExtension：注册之后，该世界所有视图的
	// Tonemap 之后都会插入 FFogOfWarSceneViewExtension 的三趟 pass（散射场 + 打包 + 合成）。
	// 反注册靠成员释放完成（引擎会把当帧引用留到渲染结束），不需要额外的 Deactivate。
	if (UWorld* World = GetWorld())
	{
		SceneFogViewExtension = FSceneViewExtensions::NewExtension<FFogOfWarSceneViewExtension>(World);
	}
	else
	{
		UE_LOG(LogFogOfWar, Warning, TEXT("Activate: 没有有效的 World，场景雾不会渲染（只有 CPU 侧视野源收集仍然可用）。"));
	}

	PrimaryActorTick.SetTickFunctionEnable(true);
}

void AFogOfWar::BeginPlay()
{
	Super::BeginPlay();

	if (bAutoActivate)
	{
		Activate();
	}
}

void AFogOfWar::Tick(float DeltaSeconds)
{
	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("Tick"), STAT_FogOfWarTick, STATGROUP_FogOfWar);

	Super::Tick(DeltaSeconds);

	UpdateSceneGpuVisionSources();
}

void AFogOfWar::Initialize()
{
	GridSize = FVector2D::ZeroVector;
	GridBottomLeftWorldLocation = FVector2D::ZeroVector;
	const FVector Origin = GetActorLocation();
	GridSize = FVector2D(FMath::Max(1.0f, WorldGridSize.X), FMath::Max(1.0f, WorldGridSize.Y));
	GridBottomLeftWorldLocation = FVector2D(
		Origin.X - GridSize.X * 0.5f,
		Origin.Y - GridSize.Y * 0.5f);
	UE_LOG(LogFogOfWar, Log, TEXT("Using actor-centered grid for world bounds. Origin=%s Size=%s"),
		*GridBottomLeftWorldLocation.ToString(), *GridSize.ToString());

	// Keep AFogOfWar scene fog decoupled from minimap sizing.
	// Minimap now computes its own scale (or uses HashGrid bounds), not FogOfWar's world bounds.
}

bool AFogOfWar::BuildVisionSourceCullPlanes(TArray<FPlane>& OutPlanes) const
{
	OutPlanes.Reset();

	const UWorld* World = GetWorld();
	if (!World)
	{
		return false;
	}

	for (FConstPlayerControllerIterator It = World->GetPlayerControllerIterator(); It; ++It)
	{
		const APlayerController* PlayerController = It->Get();
		const APlayerCameraManager* CameraManager = PlayerController ? PlayerController->PlayerCameraManager : nullptr;
		if (!CameraManager)
		{
			continue;
		}

		// 相机缓存里是上一帧实际用于渲染的视图参数（位置、朝向、FOV / 正交宽度、宽高比）。
		const FMinimalViewInfo& POV = CameraManager->GetCameraCacheView();

		int32 ViewportSizeX = 0;
		int32 ViewportSizeY = 0;
		PlayerController->GetViewportSize(ViewportSizeX, ViewportSizeY);

		// 揭雾最终落在视口的实际像素上，因此宽高比优先取视口尺寸，视图自带值只作兜底。
		const float Aspect = (ViewportSizeX > 0 && ViewportSizeY > 0)
			? static_cast<float>(ViewportSizeX) / static_cast<float>(ViewportSizeY)
			: POV.AspectRatio;

		// 相机缓存尚未填过、或该投影模式的关键尺寸为 0 时，整体放弃剔除：用 0 当尺寸算出的视锥
		// 会退化，把当前可见的源全部剔掉。宁可这一帧不剔除，也绝不误剔。
		const bool bPOVValid = (Aspect > 0.0f)
			&& (POV.ProjectionMode == ECameraProjectionMode::Orthographic
				? POV.OrthoWidth > 0.0f
				: POV.FOV > 0.0f);
		if (!bPOVValid)
		{
			OutPlanes.Reset();
			return false;
		}

		const FRotationMatrix CameraBasis(POV.Rotation);
		const FVector CameraForward = CameraBasis.GetScaledAxis(EAxis::X);
		const FVector CameraRight = CameraBasis.GetScaledAxis(EAxis::Y);
		const FVector CameraUp = CameraBasis.GetScaledAxis(EAxis::Z);
		const FVector CameraOrigin = POV.Location;

		if (POV.ProjectionMode == ECameraProjectionMode::Orthographic)
		{
			// 正交视锥是一个无限延伸的柱体：屏幕覆盖区域与相机距离无关，四个侧平面就够。
			// RTS 俯视多用正交相机，这条分支必须与透视一样成立。
			const float HalfWidth = POV.OrthoWidth * 0.5f;
			const float HalfHeight = HalfWidth / Aspect;
			const float RightOffset = FVector::DotProduct(CameraRight, CameraOrigin);
			const float UpOffset = FVector::DotProduct(CameraUp, CameraOrigin);

			OutPlanes.Emplace(CameraRight, RightOffset + HalfWidth);
			OutPlanes.Emplace(-CameraRight, -RightOffset + HalfWidth);
			OutPlanes.Emplace(CameraUp, UpOffset + HalfHeight);
			OutPlanes.Emplace(-CameraUp, -UpOffset + HalfHeight);
			continue;
		}

		// 透视视锥：四个侧平面都过相机位置，法线朝视锥内侧，PlaneDot < 0 即在内侧。
		//
		// FOV 被解释成哪个轴并不固定：AspectRatioAxisConstraint 为 MaintainXFOV 时它是水平 FOV，
		// 为 MaintainYFOV（UE 默认）时它是垂直 FOV，而未设置时取引擎全局默认值 —— 在插件里猜错
		// 就会算出比真实视锥更窄的楔形，把仍然可见的源剔掉。这里不猜：两种解释各算一组半角，
		// 逐轴取较大者。它在 MaintainYFOV 下恰好等于真实视锥，在 MaintainXFOV 下只会比真实视锥
		// 更宽，所以无论全局默认是什么都不会误剔（代价最坏是宽屏下多留一点源）。
		const float TanHalfFOV = FMath::Tan(FMath::DegreesToRadians(POV.FOV * 0.5f));
		const float HalfFOVX = FMath::Atan(TanHalfFOV * FMath::Max(1.0f, Aspect));
		const float HalfFOVY = FMath::Atan(TanHalfFOV * FMath::Max(1.0f, 1.0f / Aspect));
		const float CosX = FMath::Cos(HalfFOVX);
		const float SinX = FMath::Sin(HalfFOVX);
		const float CosY = FMath::Cos(HalfFOVY);
		const float SinY = FMath::Sin(HalfFOVY);

		const FVector LeftNormal = (CameraForward * CosX + CameraRight * SinX).GetSafeNormal();
		const FVector RightNormal = (CameraForward * CosX - CameraRight * SinX).GetSafeNormal();
		const FVector TopNormal = (CameraForward * CosY + CameraUp * SinY).GetSafeNormal();
		const FVector BottomNormal = (CameraForward * CosY - CameraUp * SinY).GetSafeNormal();

		OutPlanes.Emplace(LeftNormal, FVector::DotProduct(LeftNormal, CameraOrigin));
		OutPlanes.Emplace(RightNormal, FVector::DotProduct(RightNormal, CameraOrigin));
		OutPlanes.Emplace(TopNormal, FVector::DotProduct(TopNormal, CameraOrigin));
		OutPlanes.Emplace(BottomNormal, FVector::DotProduct(BottomNormal, CameraOrigin));
	}

	return OutPlanes.Num() > 0;
}

bool AFogOfWar::IsVisionSourcePossiblyVisible(const TArray<FPlane>& InPlanes, const FVector& InCenter, float InRadiusCm)
{
	for (const FPlane& Plane : InPlanes)
	{
		// PlaneDot < 0 表示在视锥内侧。圆心到平面的有符号距离小于 -半径，说明整个圆都落在这个
		// 平面之外，它的并集不可能覆盖任何屏幕像素 —— 对屏幕空间的揭雾遮罩零贡献，可安全剔除。
		if (Plane.PlaneDot(InCenter) < -InRadiusCm)
		{
			return false;
		}
	}
	return true;
}

void AFogOfWar::UpdateSceneGpuVisionSources()
{
	const double TotalStartTime = FPlatformTime::Seconds();

	// "本帧不画雾"的**唯一**出口 —— 两件事必须一起做，所以它们只能有一个出口：
	//  ① 告诉渲染侧"不遮蔽"（bSceneFogActive = false → 连一次全屏 pass 都不注入）；
	//  ② **撤掉视野场的发布**（FMassBattleFogVisionField::bEnabled = false）。
	// 第 ② 件容易被忽略但同样重要：消费方（Agent/FX 渲染器、音频门控）手里握着的是上一帧的快照，
	// 只做 ① 会留下"画面上没有雾、敌人却依然被遮住或被静音"这种半生效状态。
	// 因此下面每一条"不画雾"的分支都必须经这里返回，不能再各自散落地 return。
	auto SkipFogThisFrame = [this]()
	{
		// 顺序有意：先撤发布。下面的 UploadSceneGpuVisionSources 在"扩展不可用"时会直接返回、
		// 连发布都不会做 —— 而"渲染扩展不在"恰恰是最需要把上一帧的启用快照撤掉的情形之一。
		// 正常路径上这里会发布两次（这次 + Upload 内那次），幂等，代价只有一次结构体赋值。
		FMassBattleFogVisionFieldProvider::Set(FMassBattleFogVisionField());   // bEnabled = false
		FMassBattleFogVisionFieldProvider::ClearVisionSources();              // 本帧没有源，消费方一律不遮蔽
		UploadSceneGpuVisionSources(/*bSceneFogActive=*/false);
	};

	if (!SceneFogViewExtension.IsValid())
	{
		// 扩展不在（未 Activate / 已销毁）：雾本来就不会画，但视野场同样要撤 ——
		// 否则上一帧留下的"已启用"快照会继续遮住敌人。
		SkipFogThisFrame();
		return;
	}

	// ---- 闸门 1：业务侧按全局游戏状态给出的裁决 ----
	// 来源 UMassBattleGlobalVarFunctionLibrary::CanDrawFog（经 FFogOfWarCanDrawFogProvider 注册进来）：
	// 编辑场景与主菜单不画，模拟 / 训练 / 调试画。它与本 Actor 的总开关是**与**的关系，语义不同 ——
	// 那个是"我这次不想用这个插件"，这个是"现在这个状态下不该有雾"。
	//
	// 放在收集之前：不画雾的帧连 HashGrid 都不用遍历，雾是零成本（编辑场景里尤其重要 ——
	// 那里既没有迷雾需求，也不该为它每帧扫全图）。
	if (!FFogOfWarCanDrawFogProvider::CanDrawFog())
	{
		static bool bLoggedFogDisabledByGameState = false;
		if (!bLoggedFogDisabledByGameState)
		{
			bLoggedFogDisabledByGameState = true;
			UE_LOG(LogFogOfWar, Log,
				TEXT("场景雾已按全局游戏状态关闭：CanDrawFog() 返回 false（编辑场景 / 主菜单 / 全局变量子系统不可用）。")
				TEXT("切到模拟·训练·调试状态后会自动恢复。"));
		}

		SkipFogThisFrame();
		return;
	}

	const int32 SafeMaxSources = FMath::Max(1, MaxSceneGpuVisionSources);

	// 本帧的视野源清单：Reset 保留容量，Add 到 Num == 实际条数。交给渲染线程之后，下一帧会换回
	// 上一帧用过的缓冲，因此稳态下这里不产生任何分配。
	SceneGpuVisionSources.Reset();
	CpuVisionSourceCircles.Reset();
	CpuVisionSourceDirs.Reset();
	SceneGpuVisionSourceDirs.Reset();

	int32 VisitedCells = 0;
	int32 VisitedAgents = 0;

	// ---- 闸门 2：本插件总开关 + Mass 子系统可用性（World 为空即总开关关闭）----
	UWorld* World = bEnableSceneGpuVisionSources ? GetWorld() : nullptr;
	UMassEntitySubsystem* EntitySubsystem = World ? World->GetSubsystem<UMassEntitySubsystem>() : nullptr;
	UMassBattleHashGridSubsystem* HashGrid = World ? World->GetSubsystem<UMassBattleHashGridSubsystem>() : nullptr;
	if (!EntitySubsystem || !HashGrid)
	{
		// 雾系统不可用（总开关关闭 / 子系统缺失 / 世界正在销毁）：告诉渲染侧"本帧不遮蔽"，画面完全不受
		// 迷雾影响，而不是停在上一帧的旧圆盘上。
		// 注意这与"有雾、但本帧一条源都没收到"是两种不同语义：后者走下面的正常路径
		// （bSceneFogActive = true），由"覆盖率场全 0"表达成整屏遮蔽 —— 那才是正确的画面。
		SkipFogThisFrame();
		return;
	}

	FMassEntityManager& EntityManager = EntitySubsystem->GetMutableEntityManager();

	// 观察队伍：既决定"本帧要不要画雾"，也决定"收哪一队的视野源"。来自外部注册的提供者
	// （FFogOfWarViewingTeamProvider，本工程注册的是 UMassBattleGlobalVarFunctionLibrary::GetTeam）；
	// 提供者未注册、或注册方返回负值时，这里都得到 INDEX_NONE。
	const int32 ViewingTeamIndex = FFogOfWarViewingTeamProvider::GetViewingTeam(this);

	// ---- 闸门 3：观察者（INDEX_NONE）/ 管理员（127）：完全不画雾 ----
	// 这两个角色要能不受遮蔽地查看整张地图，这正是队伍面板上那两个按钮的用途；传 false 时渲染侧
	// 连一次全屏 pass 都不注入（见 FFogOfWarSceneViewExtension::UploadFrameData_GameThread 的 ①），
	// 与"雾开着、只是本帧一条视野源都没收到"那种**整屏遮蔽**是两种不同语义，不能混为一谈。
	//
	// 放在收集之前：观察整张地图期间不必遍历 HashGrid，雾是零成本 —— 而这恰恰是"看全局"时最需要的。
	//
	// ⚠ 提供者未注册时会落到同一个分支（GetViewingTeam 对"未注册"与"注册方说是观察者"返回同一个值）。
	//   这是刻意的：本插件无权替业务决定"不知道该显示谁"时该画什么，而"不遮蔽"是更安全的一侧
	//   （配置缺失的后果至多是看不到雾，而不是把谁的视野糊掉）。下面这条日志把两种成因都写出来，
	//   省得日后有人把"没注册"误当成"观察者模式生效了"。
	if (ViewingTeamIndex == INDEX_NONE || ViewingTeamIndex == 127)
	{
		static bool bLoggedFogDisabledByTeam = false;
		if (!bLoggedFogDisabledByTeam)
		{
			bLoggedFogDisabledByTeam = true;
			UE_LOG(LogFogOfWar, Log,
				TEXT("场景雾已按观察队伍关闭：当前视角队伍是观察者/管理员（INDEX_NONE 或 127），本帧起不再注入任何雾 pass。")
				TEXT("若这不是预期行为，先确认观察队伍提供者已注册 —— 未注册时本查询同样返回 INDEX_NONE。"));
		}

		SkipFogThisFrame();
		return;
	}

	// 走到这里视角队伍一定是一个具体队伍（INDEX_NONE 与 127 都已在上面返回），因此视野源**总是**
	// 按队伍过滤：只收集与本地玩家同队的单位视野，避免敌方单位周围也被揭雾。
	// 当前显示场域：0 = 物理域（原 FTrace/FMassVisionFragment 链），1..N = 场域链。
	// 每个域只发布自己的视野源，不做并集；切换 CurrentField 即切换整条显示/显隐链。
	const int32 CurrentField = FMath::Max(0, FFogOfWarCurrentFieldProvider::GetCurrentField(this));

	// 视图剔除平面每帧只构建一次，供全部视野源复用。开关关闭或相机不可用时平面为空，
	// IsVisionSourcePossiblyVisible 恒返回 true，收集循环里不需要再为开关分支。
	TArray<FPlane> ViewCullPlanes;
	const bool bUseViewCulling = bCullVisionSourcesOutOfView && BuildVisionSourceCullPlanes(ViewCullPlanes);
	int32 CulledSources = 0;
	int32 ContainedSources = 0;
	// 频段边界对应实际视距，物理视野和传统雾效仍沿用投影余量。
	const float RenderPadding = CurrentField > 0 && CVarBandOverlay.GetValueOnGameThread() > 0
		? 0.f : SceneGpuVisionSourceRadiusPadding;

	// 单格内的候选视野源：逐格复用同一块内存，避免每格一次分配。它只服务于"圆盘包含剔除"，
	// 通过剔除的候选才收进本帧清单。CellDirs 与 CellSources **同索引、同增删**：扇形参数必须
	// 跟着自己的源一起被包含剔除回收，否则两条数组会错位（源 A 用上源 B 的朝向）。
	TArray<FVector4f> CellSources;
	TArray<FVector4f> CellDirs;

	const double CollectStartTime = FPlatformTime::Seconds();
	auto UploadCellVisionSources = [this, SafeMaxSources, ViewingTeamIndex, CurrentField, RenderPadding, &EntityManager, &VisitedCells, &VisitedAgents, &ViewCullPlanes, bUseViewCulling, &CulledSources, &ContainedSources, &CellSources, &CellDirs](const FHashGridAgentCell& Cell)
	{
		if (SceneGpuVisionSources.Num() >= SafeMaxSources)
		{
			return;
		}

		VisitedCells++;
		CellSources.Reset();
		CellDirs.Reset();  // 必须与 CellSources 同步清空：跨格残留会让扇形参数与源错位
		for (const FAgentGridData& AgentData : Cell.Agents)
		{
			VisitedAgents++;

			// 本格已收下的候选 + 已收进清单的源，合起来不得超过容量。
			if (SceneGpuVisionSources.Num() + CellSources.Num() >= SafeMaxSources)
			{
				break;
			}

			// 视野源规则（有效性 + 队伍过滤 + 半径余量）统一收敛在 TryGetVisionSourceRadius 内，
			// 与 CPU 侧逐队收集共用同一份规则；这里只负责"筛选 + 写进 GPU 缓冲 + 计数"。
			// 队伍过滤直接用 ViewingTeamIndex：走到这里它必定是一个具体队伍（观察者/管理员已在函数
			// 开头返回，不会收集任何源），因此不存在"按 INDEX_NONE 过滤 = 不过滤"那种歧义。
			float UploadRadius = 0.0f;
			float SightRadiusCm = 0.0f;
			// 扇形参数与半径在同一次判定里取回：朝向碎片的读取与"要不要读"的决策都收在
			// TryGetVisionSourceRadius 内部，这里不再单独查一次碎片（见该函数的参数说明）。
			FVector2D SectorForward(1.0, 0.0);
			float SectorHalfAngleCos = 2.0f;
			float SourceMaxLastCommandAge = 0.0f;
			EMassBattleFogSensor Sensor = EMassBattleFogSensor::Physical;
			if (!TryGetActiveVisionSource(
				EntityManager,
				AgentData,
				CurrentField,
				ViewingTeamIndex,
				RenderPadding,
				UploadRadius,
				/*OutTeamIndex=*/nullptr,
				&SightRadiusCm,
				&SectorForward,
				&SectorHalfAngleCos,
				&SourceMaxLastCommandAge, &Sensor))
			{
				continue;
			}

			const FVector WorldLocation = Cell.CellLocation + AgentData.GetRelativeLocation();

			// 同一批源也发布给 CPU（MassBattle 的视野源查询集），供渲染/音频侧逐帧判"看不见就遮"。
			//
			// ① 用**未加余量的真实视距**（SightRadiusCm），与地图可见层的口径一致 —— 余量是给投影/抖动
			//    留的缓冲，拿它判可见性等于凭空放大视野；
			// ② 排在**视图剔除之前**：被剔除的源不可能影响任何输出像素（对 GPU 场而言），但对"某点在不在
			//    视野内"这个问题它们依然有效，保留只会多判一点可见 —— 方向安全（宁可多画，不要凭空少画）；
			// ③ 扇形参数直接复用同一次解析的结果：GPU 场与 CPU 判定用的是同一个形状，不会各判一套；
			// CPU only. Keep the sensor identity per shape so overlapping RF and radar sectors differ.
			const float SensorId = static_cast<float>(Sensor);
			CpuVisionSourceCircles.Add(FVector4f(
				static_cast<float>(WorldLocation.X), static_cast<float>(WorldLocation.Y),
				SightRadiusCm, SourceMaxLastCommandAge));
			CpuVisionSourceDirs.Add((SectorHalfAngleCos < 1.0f)
				? FVector4f(
					static_cast<float>(SectorForward.X), static_cast<float>(SectorForward.Y),
					SectorHalfAngleCos, SensorId)
				: FVector4f(0.0f, 0.0f, 2.0f, SensorId));

			// 视图剔除。必须排在"上限截断"之前：若先截断，完全落在屏幕外的源会先占满
			// MaxSceneGpuVisionSources 的名额，把屏幕内的源挤出去，画面直接丢视野。
			// 半径计入判定，是因为圆心在视锥外、圆本身仍压进屏幕的源依然有贡献。
			if (bUseViewCulling
				&& !IsVisionSourcePossiblyVisible(ViewCullPlanes, WorldLocation, UploadRadius + VisionSourceCullExtraMarginCm))
			{
				CulledSources++;
				continue;
			}

			const FVector4f Candidate(static_cast<float>(WorldLocation.X), static_cast<float>(WorldLocation.Y), UploadRadius, 0.0f);

			// 扇形参数：张角与朝向由 TryGetVisionSourceRadius → TryGetVisionSector 一并解析
			// （与 CPU 侧探索层共用同一份"揭雾形状"实现，两条链路不会各判一套）。
			// 哨兵约定：HalfAngleCos >= 1 = 全向（张角 >= 360 / <= 0），写 (0, 0, 2) ——
			// 着色器看到 Dir.z >= 1 就整段跳过方向判定，行为与旧的圆形揭雾完全一致。
			const FVector4f CandidateDir = (SectorHalfAngleCos < 1.0f)
				? FVector4f(
					static_cast<float>(SectorForward.X), static_cast<float>(SectorForward.Y),
					SectorHalfAngleCos, 0.0f)
				: FVector4f(0.0f, 0.0f, 2.0f, 0.0f);

			// 圆盘包含剔除（判据见 IsDiscContainedIn，集合等价、零画面误差）：
			// ① 本格已收下的某个候选包含本候选 → 本候选整条丢掉；
			// ② 本候选包含本格已收下的某个候选 → 把被包含的那条回收（它已无必要保留）。
			// 搜索范围就是同一个 HashGrid 格（250cm 量级），覆盖"单位挤在一起 / 单位贴着自己的建筑"
			// 这类最常见的重叠；跨格的大圆包小圆不会被这次剔除发现 —— 这不影响正确性（被删掉的源一定
			// 是冗余的），只影响收益上限。
			// 频段扇形的外接圆不等于其覆盖面，只有全向源才能据此剔除别的源。物理域保留原行为。
			bool bContained = false;
			for (int32 KeptIndex = CellSources.Num() - 1; KeptIndex >= 0; --KeptIndex)
			{
				const FVector4f& Kept = CellSources[KeptIndex];
				if ((CurrentField == 0 || CellDirs[KeptIndex].Z >= 1.f) && IsDiscContainedIn(Candidate, Kept))
				{
					bContained = true;
					break;
				}
				if ((CurrentField == 0 || CandidateDir.Z >= 1.f) && IsDiscContainedIn(Kept, Candidate))
				{
					CellSources.RemoveAtSwap(KeptIndex);
					CellDirs.RemoveAtSwap(KeptIndex);
				}
			}

			if (bContained)
			{
				ContainedSources++;
				continue;
			}

			CellSources.Add(Candidate);
			CellDirs.Add(CandidateDir);
		}

		// 通过两道剔除的格内候选按遍历顺序收进清单。顺序无要求：散射时重叠圆盘之间取并集，
		// 与先后无关。两条数组必须同时追加，保持同索引。
		for (int32 SourceIndex = 0; SourceIndex < CellSources.Num(); ++SourceIndex)
		{
			if (SceneGpuVisionSources.Num() >= SafeMaxSources)
			{
				break;
			}
			SceneGpuVisionSources.Add(CellSources[SourceIndex]);
			SceneGpuVisionSourceDirs.Add(CellDirs[SourceIndex]);
		}
	};

	for (const TPair<FIntVector, TSharedPtr<FAgentGridBlock>>& BlockPair : HashGrid->AgentGrid)
	{
		if (SceneGpuVisionSources.Num() >= SafeMaxSources)
		{
			break;
		}
		if (!BlockPair.Value.IsValid())
		{
			continue;
		}

		const FAgentGridBlock& Block = *BlockPair.Value;
		for (TConstSetBitIterator<> CellIt(Block.OccupiedCells.OccupiedCellBitArray); CellIt; ++CellIt)
		{
			if (SceneGpuVisionSources.Num() >= SafeMaxSources)
			{
				break;
			}

			UploadCellVisionSources(Block.Cells[CellIt.GetIndex()]);
		}
	}
	const float CollectMs = static_cast<float>((FPlatformTime::Seconds() - CollectStartTime) * 1000.0);

	// 把清单交给渲染线程：一次加锁交换，游戏线程不碰任何图形资源。
	//（旧路径每帧在游戏线程重建一张 RHI 纹理并把 64KB 整块传上去，UploadMs 记的是那个代价。）
	//
	// 注意：UploadSceneGpuVisionSources 会把清单整个交换走（换回来的是上一帧的缓冲），
	// 因此"本帧源数"必须在交出之前先记下来，否则统计读到的是上一帧的条数。
	const int32 SourceCount = SceneGpuVisionSources.Num();

	const double UploadStartTime = FPlatformTime::Seconds();
	// 走到这里说明雾系统本身是好的（开关开着、子系统存在），因此本帧一律要遮蔽画面：
	// 即使一条视野源都没收到（相机移出所有单位的视野范围，或源被视图剔除干净），
	// 也应该表现为整屏迷雾，而不是迷雾消失。
	UploadSceneGpuVisionSources(/*bSceneFogActive=*/true);
	const float UploadMs = static_cast<float>((FPlatformTime::Seconds() - UploadStartTime) * 1000.0);

	if (bEnableSceneGpuVisionPerformanceStats)
	{
		const float TotalMs = static_cast<float>((FPlatformTime::Seconds() - TotalStartTime) * 1000.0);
		RecordSceneGpuVisionPerfStats(TotalMs, CollectMs, UploadMs, VisitedCells, VisitedAgents, CulledSources, ContainedSources, SourceCount);
	}
}

void AFogOfWar::EnsureVisionFieldTexture(FIntPoint InTexelCount)
{
	if (InTexelCount.X <= 0 || InTexelCount.Y <= 0)
	{
		return;
	}

	// 稳态（地图没换、场分辨率没变）：一次整数比较就返回，不做任何资源操作。
	if (VisionFieldTexture && VisionFieldTexelCount == InTexelCount)
	{
		return;
	}

	// 走到这里说明是换图 / 场分辨率变化级别的事件。释放旧纹理前必须先确认渲染线程已经放掉它：
	// 上一帧的 RDG 可能正以"外部纹理"的形式引用着这张 RHI 资源（见 FFogOfWarSceneViewExtension
	// 的 RegisterExternalTexture），直接换掉会让那次引用悬空。等一次渲染线程是可接受的代价 ——
	// 这条路径在一次对局里只会走一两次，而不是每帧。
	if (VisionFieldTexture)
	{
		FlushRenderingCommands();
		VisionFieldTexture = nullptr;
	}

	UTextureRenderTarget2D* NewTexture = NewObject<UTextureRenderTarget2D>(this, TEXT("FogVisionField"));

	// 显式指定 PF_R8G8 且**强制线性 gamma**：场里存的是"覆盖率 × 255"的原始整数，任何 sRGB
	// 往返都会把它变成非线性值，遮蔽阈值就不再有几何意义（差 1 个字节的覆盖率会变成差几个百分点的半径）。
	NewTexture->InitCustomFormat(
		static_cast<uint32>(InTexelCount.X),
		static_cast<uint32>(InTexelCount.Y),
		PF_R8G8,
		/*bInForceLinearGamma=*/true);
	NewTexture->bAutoGenerateMips = false;
	// 清成 R = 255（全可见）：见头文件里"为什么初始内容不是全黑"的说明 —— 全黑的语义是
	// "哪里都不可见"，一旦消费方在打包趟写出第一帧之前就采样，整场敌人与特效会一次性消失。
	NewTexture->ClearColor = FLinearColor(1.0f, 0.0f, 0.0f, 1.0f);
	NewTexture->UpdateResourceImmediate(/*bClearRenderTarget=*/true);

	VisionFieldTexture = NewTexture;
	VisionFieldTexelCount = InTexelCount;

	UE_LOG(LogFogOfWar, Log,
		TEXT("视野场纹理已重建：%dx%d（PF_R8G8，初始内容为“全可见”，等待第一次打包趟写入）。"),
		InTexelCount.X, InTexelCount.Y);
}

void AFogOfWar::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// 撤下视野场。消费方（Agent/FX 渲染器）手里握着的是弱引用 + 一组世界→UV 换算参数；
	// 换图 / Actor 重建后若还留着旧的，消费方就会拿一张已经对不上地图的场去判断可见性 ——
	// 表现为"敌人凭空消失一片"，而且不会有任何报错。
	FMassBattleFogVisionFieldProvider::Reset();
	FMassBattleFogVisionFieldProvider::ClearVisionSources();
	FMassBattleCommunicationRevealProvider::Reset();

	Super::EndPlay(EndPlayReason);
}

void AFogOfWar::UploadSceneGpuVisionSources(bool bSceneFogActive)
{
	if (!SceneFogViewExtension.IsValid())
	{
		return;
	}

	// 观察队伍：既决定视野源过滤（收集阶段已经用过一次），也决定向提供者要哪一支队伍的探索层。
	const int32 ViewingTeamIndex = FFogOfWarViewingTeamProvider::GetViewingTeam(this);

	// 场几何与已探索层共用同一次查询：提供者给出的地图矩形就是逐格探索层的矩形，
	// 而视野场必须与它同矩形（G 通道直接沿用场的 UV），否则灰雾会整体错位。
	// 拿不到提供者时退回本 Actor 自己的网格范围（WorldGridSize 派生的那份），此时只有二态雾。
	FVector2D FieldWorldMin = GridBottomLeftWorldLocation;
	FVector2D FieldWorldSize = GridSize;

	const int32 CurrentField = FMath::Max(0, FFogOfWarCurrentFieldProvider::GetCurrentField(this));
	const FLinearColor CurrentFieldColor = FFogOfWarFieldColorProvider::GetFieldColor(this, CurrentField);
	FFogOfWarExploredLayerView ExploredView;
	if (FFogOfWarExploredLayerProvider::GetExploredLayer(ViewingTeamIndex, CurrentField, ExploredView))
	{
		FieldWorldMin = ExploredView.WorldMin;
		FieldWorldSize = ExploredView.WorldSize;

		// 版本号不变就不重新取：探索层每秒只变几次，而这里是每帧一次。
		if (ExploredView.Version != SceneFogExploredLayerSourceVersion)
		{
			const int64 CellCount = static_cast<int64>(ExploredView.Width) * static_cast<int64>(ExploredView.Height);
			const int32 ByteCount = static_cast<int32>((CellCount + 7) / 8);

			// 位打包布局与外部位图完全一致（都是 LSB-first 位流），所以这里只是一次 memcpy：
			// 不需要在 CPU 端展开成逐格字节，也就不需要为展开准备任何中间缓冲。
			// 先清零再拷——位图的字节数不一定是 4 的倍数，最后一个 word 的高位必须保持 0，
			// 否则那几个位会被着色器当成“已探索”。
			FFogOfWarSceneExploredLayer ExploredLayer;
			ExploredLayer.PackedBits.SetNumZeroed(static_cast<int32>((CellCount + 31) / 32));
			FMemory::Memcpy(ExploredLayer.PackedBits.GetData(), ExploredView.Bitmap, ByteCount);
			ExploredLayer.Extent = FIntPoint(ExploredView.Width, ExploredView.Height);
			ExploredLayer.Version = ExploredView.Version;

			SceneFogExploredLayerSourceVersion = ExploredView.Version;
			SceneFogViewExtension->UploadExploredLayer_GameThread(ExploredLayer);
		}
	}
	else if (SceneFogExploredLayerSourceVersion != INDEX_NONE)
	{
		// 提供者不可用（未注册 / 网格未就绪 / 观察队伍不可用）：主动清掉灰雾让画面回到二态，
		// 而不是继续展示上一次的快照 —— 那份数据可能属于另一张地图或另一支队伍。
		SceneFogExploredLayerSourceVersion = INDEX_NONE;
		SceneFogViewExtension->UploadExploredLayer_GameThread(FFogOfWarSceneExploredLayer());
	}

	// 参数快照与视野源一起交给渲染线程：渲染线程只认这一份，既保证同帧一致，
	// 也让这些旋钮在 PIE 里改动能立刻生效（不必重启场景）。
	FFogOfWarSceneFogSettings Settings;
	Settings.EdgeWidthCm = FMath::Max(FogEdgeWidth, 0.0f);
	Settings.NotVisibleRegionBrightness = FMath::Clamp(NotVisibleRegionBrightness, 0.0f, 1.0f);
	Settings.ExploredRegionBrightness = FMath::Clamp(ExploredRegionBrightness, 0.0f, 1.0f);
	Settings.Opacity = FMath::Clamp(SceneFogOpacity, 0.0f, 1.0f);
	Settings.FieldColor = CurrentFieldColor;
	const int32 BandMode = CVarBandOverlay.GetValueOnGameThread();
	if (CurrentField > 0 && BandMode > 0)
	{
		Settings.BandIndex = CurrentField;
		Settings.EdgeWidthCm = 0.f;
		// 只计剔除后的源。密集视图直接退到静态轮廓，不随重叠数累加亮度。
		if (BandMode >= 2 && GetWorld())
		{
			const float Detail = 1.f - FMath::SmoothStep(64.f, 128.f, float(SceneGpuVisionSources.Num()));
			Settings.BandPhaseAndDetail = FVector2f(float(FMath::Frac(GetWorld()->GetTimeSeconds() / 8.0)), Detail);
		}
	}
	Settings.PlaneZ = SceneFogWorldPlaneZ;

	// 视野场几何算**一次**、用两处：① 决定持久 RT 要不要重建（打包趟的输出尺寸就来自它）；
	// ② 判定"本帧的场是否真的可用"（bEnabled 的门之一）。
	const FFogOfWarSceneVisionField Field = ComputeSceneFogVisionField(FieldWorldMin, FieldWorldSize, VisionFieldTexelSizeCm);

	EnsureVisionFieldTexture(Field.TexelCount);

	// 把"本帧迷雾是否生效"发布给其余系统（消费方据此决定敌方单位/特效该不该遮蔽）。
	//
	// bEnabled 只在"本帧真的要画雾"时置位：观察者/管理员、或总开关关闭时画面本来就没有雾，
	// 此时若还让消费方按旧的可见性去遮敌人，就会出现"画面上没有雾、敌人却凭空消失"。
	{
		FMassBattleFogVisionField Snapshot;
		Snapshot.bEnabled = bSceneFogActive && VisionFieldTexture != nullptr && Field.IsValid();
		FMassBattleFogVisionFieldProvider::Set(Snapshot);

		// 本帧的视野源集（内部构建索引，每帧一次）：消费方（Agent/FX 渲染处理器）据此逐帧判
		// "敌方单位/特效该不该画"。它与上面的 bEnabled 是一对 —— 只有真的在画雾时才发布，
		// 否则消费方会因为"没有源"而把所有敌人藏起来（画面上却没有雾）。
		FMassBattleFogVisionFieldProvider::SetVisionSources(CpuVisionSourceCircles, CpuVisionSourceDirs);
	}

	// 清单本身会被交换走，换回来的是上一帧用过的缓冲（见调用方开头的 Reset）。
	SceneFogViewExtension->UploadFrameData_GameThread(
		SceneGpuVisionSources,
		SceneGpuVisionSourceDirs,
		Settings,
		Field,
		bSceneFogActive,
		VisionFieldTexture);
}

int32 AFogOfWar::CollectVisionSourcesByTeam(TArray<TArray<FFogVisionSource>>& OutSourcesByTeam, int32 InTeamCount, int32* OutHighestTeamIndexSeen, int32 InFieldIndex) const
{
	const int32 ActiveField = (InFieldIndex >= 0)
		? InFieldIndex
		: FMath::Max(0, FFogOfWarCurrentFieldProvider::GetCurrentField(this));
	const int32 SafeTeamCount = FMath::Max(0, InTeamCount);

	// 输出整体覆盖：桶数 = 队伍数（不足的队伍就是空桶，调用方据此跳过该队）。
	OutSourcesByTeam.Reset(SafeTeamCount);
	OutSourcesByTeam.SetNum(SafeTeamCount);
	if (OutHighestTeamIndexSeen)
	{
		*OutHighestTeamIndexSeen = INDEX_NONE;
	}

	UWorld* World = GetWorld();
	UMassEntitySubsystem* EntitySubsystem = World ? World->GetSubsystem<UMassEntitySubsystem>() : nullptr;
	UMassBattleHashGridSubsystem* HashGrid = World ? World->GetSubsystem<UMassBattleHashGridSubsystem>() : nullptr;
	if (!EntitySubsystem || !HashGrid || SafeTeamCount <= 0)
	{
		return 0;
	}

	const FMassEntityManager& EntityManager = EntitySubsystem->GetMutableEntityManager();

	// 每队上限：0 = 不限（默认）。**故意不与渲染侧的 MaxSceneGpuVisionSources 共用** ——
	// 那条是渲染预算的保险丝（且 GPU 侧截断前已做过视图剔除 + 圆盘包含剔除），而本函数服务的是
	// "该队所有视野源的并集"这条逻辑语义，CPU 侧没有任何可用的剔除依据（探索层是全图历史，
	// 不能按本机视口裁剪），所以任何截断都只会让探索层凭空缺一块。
	const int32 TeamSourceLimit = FMath::Max(0, MaxCpuVisionSourcesPerTeam);

	// ★【诊断】被上限丢弃的源数。只在显式配了 CPU 侧保险丝（TeamSourceLimit > 0）时才可能非零：
	//   - 丢掉哪些取决于 HashGrid 遍历顺序 → 同一局面两次运行的探索层可能不同（不可复现）；
	//   - 视距较小时（圆盘远小于地图）会真的缺掉一整支部队覆盖的区域，而画面/日志上都看不出来。
	// 把"丢了多少"记下来并限频告警，避免这种精度损失被性能数字掩盖。
	int32 TruncatedSources = 0;

	int32 TotalSources = 0;
	for (const TPair<FIntVector, TSharedPtr<FAgentGridBlock>>& BlockPair : HashGrid->AgentGrid)
	{
		if (!BlockPair.Value.IsValid())
		{
			continue;
		}

		const FAgentGridBlock& Block = *BlockPair.Value;
		for (TConstSetBitIterator<> CellIt(Block.OccupiedCells.OccupiedCellBitArray); CellIt; ++CellIt)
		{
			const FHashGridAgentCell& Cell = Block.Cells[CellIt.GetIndex()];
			for (const FAgentGridData& AgentData : Cell.Agents)
			{
				// 先按"不过滤队伍"的规则判定，拿到该 Agent 的队伍下标后再决定落哪个桶：
				// 越界队伍因此也能被计入 OutHighestTeamIndexSeen（自检用），而不是被静默丢弃。
				int32 AgentTeamIndex = INDEX_NONE;
				float RadiusCm = 0.0f;
				float SightRadiusCm = 0.0f;
				FVector2D SectorForward(1.0, 0.0);
				float SectorHalfAngleCos = 2.0f;
				if (!TryGetActiveVisionSource(
					EntityManager,
					AgentData,
					ActiveField,
					INDEX_NONE,
					SceneGpuVisionSourceRadiusPadding,
					RadiusCm,
					&AgentTeamIndex,
					&SightRadiusCm,
					&SectorForward,
					&SectorHalfAngleCos))
				{
					continue;
				}

				if (OutHighestTeamIndexSeen && AgentTeamIndex > *OutHighestTeamIndexSeen)
				{
					*OutHighestTeamIndexSeen = AgentTeamIndex;
				}

				// 越界队伍 / 无队伍碎片：不落桶。
				if (!OutSourcesByTeam.IsValidIndex(AgentTeamIndex))
				{
					continue;
				}

				// 每队各自受 MaxCpuVisionSourcesPerTeam 约束；默认 0 = 不限，因此常态下这里不会截断。
				TArray<FFogVisionSource>& TeamSources = OutSourcesByTeam[AgentTeamIndex];
				if (TeamSourceLimit > 0 && TeamSources.Num() >= TeamSourceLimit)
				{
					++TruncatedSources; // ★【诊断】本队名额已满（仅在显式设了 CPU 侧保险丝时可能发生）
					continue;
				}

				const FVector WorldLocation = Cell.CellLocation + AgentData.GetRelativeLocation();

				FFogVisionSource& Out = TeamSources.AddDefaulted_GetRef();
				Out.WorldLocation = FVector2D(WorldLocation.X, WorldLocation.Y);
				Out.RadiusCm = RadiusCm;
				Out.SightRadiusCm = SightRadiusCm;
				// 揭雾形状随源一起交给 CPU 消费者（探索层 / 可见层都要按同一形状裁剪，
				// 否则画面上看不见的地方会被 CPU 侧标成"已探索 / 可见"）。
				Out.ForwardDir = SectorForward;
				Out.HalfAngleCos = SectorHalfAngleCos;
				++TotalSources;
			}
		}
	}

	// ★【诊断】截断告警（限频 10s，避免每次刷新都刷屏）：把"静默丢数据"变成一条明确记录。
	// 本函数在刷新路径上每次调用一次（本工程约每 2s），限频后最多每 10s 一条。
	if (TruncatedSources > 0)
	{
		static double LastTruncWarnTime = -1.0;
		const double NowSeconds = World ? World->GetTimeSeconds() : 0.0;
		if (LastTruncWarnTime < 0.0 || (NowSeconds - LastTruncWarnTime) >= 10.0)
		{
			LastTruncWarnTime = NowSeconds;
			UE_LOG(LogFogOfWar, Warning,
				TEXT("[诊断] 视野源被每队上限截断 %d 条（MaxCpuVisionSourcesPerTeam=%d，该队名额已满，按 HashGrid 遍历顺序丢弃靠后的单位）。")
				TEXT("被丢源的视野不进入当前可见层与已探索层：探索层结果因此取决于遍历顺序（不可复现），")
				TEXT("视距远小于地图时还会真的缺掉一整片区域。这是显式设置的 CPU 侧保险丝所致，")
				TEXT("默认 0（不限）不会有此问题；要恢复完整探索请把它调回 0 或调到不小于同队最大单位数。"),
				TruncatedSources, TeamSourceLimit);
		}
	}

	return TotalSources;
}

void AFogOfWar::RecordSceneGpuVisionPerfStats(float TotalMs, float CollectMs, float UploadMs, int32 VisitedCells, int32 VisitedAgents, int32 CulledSources, int32 ContainedSources, int32 SourceCount)
{
	SceneGpuVisionPerfTotalMsAccum += TotalMs;
	SceneGpuVisionPerfCollectMsAccum += CollectMs;
	SceneGpuVisionPerfUploadMsAccum += UploadMs;
	// 用调用方在交出清单之前记下的条数：SceneGpuVisionSources 此刻已被交换成上一帧的缓冲。
	SceneGpuVisionPerfSourceCountAccum += SourceCount;
	SceneGpuVisionPerfVisitedCellsAccum += VisitedCells;
	SceneGpuVisionPerfVisitedAgentsAccum += VisitedAgents;
	SceneGpuVisionPerfCulledSourcesAccum += CulledSources;
	SceneGpuVisionPerfContainedSourcesAccum += ContainedSources;
	SceneGpuVisionPerfSampleCount++;

	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	const double CurrentTime = World->GetTimeSeconds();
	if (CurrentTime - SceneGpuVisionPerfLastFlushTime >= SceneGpuVisionPerformanceLogInterval)
	{
		FlushSceneGpuVisionPerfStats(CurrentTime);
	}
}

void AFogOfWar::FlushSceneGpuVisionPerfStats(double CurrentTime)
{
	if (SceneGpuVisionPerfSampleCount <= 0)
	{
		return;
	}

	const float InvSamples = 1.0f / static_cast<float>(SceneGpuVisionPerfSampleCount);
	const FString CsvColumns = FString::Printf(
		TEXT("%d,%.3f,%.3f,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f"),
		SceneGpuVisionPerfSampleCount,
		SceneGpuVisionPerfTotalMsAccum * InvSamples,
		SceneGpuVisionPerfCollectMsAccum * InvSamples,
		SceneGpuVisionPerfUploadMsAccum * InvSamples,
		SceneGpuVisionPerfSourceCountAccum * InvSamples,
		SceneGpuVisionPerfVisitedCellsAccum * InvSamples,
		SceneGpuVisionPerfVisitedAgentsAccum * InvSamples,
		SceneGpuVisionPerfCulledSourcesAccum * InvSamples,
		SceneGpuVisionPerfContainedSourcesAccum * InvSamples);

	if (bLogSceneGpuVisionPerformanceToOutputLog)
	{
		UE_LOG(LogFogOfWar, Log, TEXT("[FogOfWarPerf][SceneGpuVisionAvg] %s"), *CsvColumns);
	}
	AppendSceneGpuVisionPerfCsvLine(CsvColumns);

	SceneGpuVisionPerfSampleCount = 0;
	SceneGpuVisionPerfTotalMsAccum = 0.0f;
	SceneGpuVisionPerfCollectMsAccum = 0.0f;
	SceneGpuVisionPerfUploadMsAccum = 0.0f;
	SceneGpuVisionPerfSourceCountAccum = 0;
	SceneGpuVisionPerfVisitedCellsAccum = 0;
	SceneGpuVisionPerfVisitedAgentsAccum = 0;
	SceneGpuVisionPerfCulledSourcesAccum = 0;
	SceneGpuVisionPerfLastFlushTime = CurrentTime;
}

void AFogOfWar::AppendSceneGpuVisionPerfCsvLine(const FString& CsvColumns) const
{
	if (!bWriteSceneGpuVisionPerformanceCsv || !GetWorld())
	{
		return;
	}

	const FString FilePath = FPaths::ProjectSavedDir() / Names::ScenePerformanceCsvRelativePath;
	const bool bNeedsHeader = !FPaths::FileExists(FilePath);
	FString Output;
	if (bNeedsHeader)
	{
		Output += TEXT("WorldTime,Channel,Samples,AvgTotalMs,AvgCollectMs,AvgUploadMs,AvgSourceCount,AvgVisitedCells,AvgVisitedAgents,AvgCulledSources,AvgContainedSources\n");
	}
	Output += FString::Printf(TEXT("%.3f,SceneGpuVisionAvg,%s\n"), GetWorld()->GetTimeSeconds(), *CsvColumns);
	FFileHelper::SaveStringToFile(Output, *FilePath, FFileHelper::EEncodingOptions::AutoDetect, &IFileManager::Get(), FILEWRITE_Append);
}
