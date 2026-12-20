// user_hooks.cpp — **你的代码写在这里**
// ============================================================================
// 框架把六个扩展点留给你，本文件里全是空实现 + 可直接改的示例。
// 主框架（main.cpp / probe.cpp / ui/）不用改。
//
// 六个扩展点与它们的调用线程（★ 线程搞错就是随机崩溃）：
//
//   Mod_OnReady()       Worker 线程，il2cpp 引导完成、域已挂接，只调一次
//                       → 做一次性初始化（找类、拿单例、装你自己的钩子）
//
//   Mod_OnTick()        Worker 线程，每秒一次，已 attach 域
//                       → 周期性地读游戏状态（静态字段、单例里的字段都安全）
//
//   Mod_OnFrame()       游戏**渲染**线程，每帧（面板关着也跑）
//                       → 只做纯绘制/轻量状态推进。★ 不能调 il2cpp
//
//   Mod_OnGameThread()  游戏**逻辑**线程（class_from_name 钩子里），il2cpp 已 attach
//                       → ★ 唯一能安全执行 il2cpp 调用（创建对象、调方法）的地方
//                       ★ 每次类型查找都会命中，开销大的逻辑必须自己限流
//
//   Mod_DrawPanelTabs() 渲染线程，在面板的 TabBar 里 —— 在这里 BeginTabItem 加你自己的 tab
//
//   Mod_OnShutdown()    卸载时（在 IL2CPP detour 还原之前），两种场景都会调：
//                        · 注入器主动卸载 / 热重载（ModUnload）
//                        · **游戏自己退出**（点 X / Alt+F4 / 注销，见 src/exit_guard.h）
//                       → 停你起的线程、还你借的资源
//
// ----------------------------------------------------------------------------
// ★★ 最重要的模式：跨线程请求队列 ★★
//
// ImGui 按钮回调跑在渲染线程，而「创建 Unity 对象 / 调游戏方法」只能在
// 游戏逻辑线程做。在渲染线程里直接调 = 随机崩溃（而且崩点离调用点很远）。
//
// 正确做法（下面给了完整可跑的实现）：
//
//     渲染线程按钮回调  ──写请求──▶  volatile 请求槽
//                                          │
//     游戏逻辑线程 Mod_OnGameThread() ──读请求──▶ 真正执行
//
// 请求槽用 volatile + InterlockedXxx 传递，不要用 std::mutex/std::queue
// （会引入静态 TLS 与 libstdc++ 依赖，见 main.cpp 顶部的手动映射约束）。
// ============================================================================
#include <windows.h>
#include <climits>
#include <cstdio>
#include <cstring>

#include <imgui.h>

#include "il2cpp/il2cpp_runtime.h"
#include "hook/il2cpp_hook.h"
#include "core/gcobj.h"
#include "core/config.h"
#include "core/taskbus.h"
#include "mod_config.h"
#include "probe.h"

namespace ir = il2cpp::runtime;
namespace ih = il2cpp::hook;

extern void Log(const char *fmt, ...);   // main.cpp

// ================================================================ 请求队列示例
// 一个槽 = 一个待执行的请求。真实项目里可以扩成定长环形数组。
namespace
{
    // 请求类型：示例里做一个「打印指定类的字段结构」
    enum ReqKind
    {
        REQ_NONE = 0,
        REQ_DUMP_CLASS,      // dump 一个类
        REQ_LOG_HELLO,       // 打一行日志（最小可用的验证）
    };

    struct Request
    {
        volatile LONG kind;
        char          text[128];   // 参数（类名等）
    };

    Request g_req;                       // 单槽。多个并发请求就扩成定长数组 + 原子索引
    volatile LONG g_reqSeq = 0;          // 已提交请求计数（面板显示用）
    volatile LONG g_reqDone = 0;         // 已完成请求计数

    // 上一次 dump 的结果摘要（面板回显）
    char   g_lastResult[256] = { 0 };
    volatile LONG g_hasResult = 0;

    struct FixedPoint
    {
        int64_t serializedValue;
    };

    struct DamageAttackInfo
    {
        int32_t damageType;
        int32_t padding;
        FixedPoint originAtk;
        FixedPoint atk;
        FixedPoint atkScale;
        FixedPoint atkAddition;
    };

    typedef FixedPoint (*GetAttackTimeFn)(Il2CppObject *self, const MethodInfo *method);
    typedef FixedPoint (*GetFixedPointFn)(Il2CppObject *self, const MethodInfo *method);
    typedef bool (*GetBoolFn)(Il2CppObject *self, const MethodInfo *method);
    typedef bool (*SetSpInternalFn)(
        Il2CppObject *self, FixedPoint value, bool force,
        const MethodInfo *method);
    typedef void (*CardOnTickFn)(
        Il2CppObject *self, FixedPoint deltaTime, const MethodInfo *method);
    typedef Il2CppObject *(*WaitForPostDelayFn)(
        Il2CppObject *self, Il2CppObject *wave, const MethodInfo *method);
    typedef Il2CppObject *(*DealWaveFn)(
        Il2CppObject *self, Il2CppObject *wave, Il2CppObject *nextWave,
        const MethodInfo *method);
    typedef Il2CppObject *(*DealFragmentFn)(
        Il2CppObject *self, Il2CppObject *fragment, const MethodInfo *method);
    typedef Il2CppObject *(*DealBranchPhaseFn)(
        Il2CppObject *scheduler, Il2CppObject *phase,
        Il2CppObject *handler, Il2CppObject *enemyMap,
        Il2CppObject *actionExecutors, Il2CppObject *actionValidator,
        Il2CppObject *branchId, bool blockGameFinish,
        Il2CppObject *actionBlockTimer, const MethodInfo *method);
    typedef int (*SetBattleCostFn)(
        Il2CppObject *self, int value, int side, const MethodInfo *method);
    typedef int (*GetLifePointFn)(
        Il2CppObject *self, int side, const MethodInfo *method);
    typedef int (*GetMaxLifePointFn)(
        Il2CppObject *self, const MethodInfo *method);
    typedef void (*SetLifePointFn)(
        Il2CppObject *self, int value, int side, bool force,
        const MethodInfo *method);
    typedef FixedPoint (*CalculateDamageNoEventFn)(
        Il2CppObject *target, Il2CppObject *source, DamageAttackInfo atkInfo, const MethodInfo *method);
    typedef bool (*IsInHitRangeFn)(
        Il2CppObject *self, const void *option, const MethodInfo *method);
    typedef bool (*CheckTargetInOriginRangeFn)(
        Il2CppObject *self, Il2CppObject *target, const MethodInfo *method);
    struct Vector2
    {
        float x;
        float y;
    };
    typedef Il2CppObject *(*FindTargetsInRangeFn)(
        Il2CppObject *self, Vector2 pos, const MethodInfo *method);
    typedef Il2CppObject *(*FindTargetsAtLocatableFn)(
        Il2CppObject *self, Il2CppObject *locate, const MethodInfo *method);
    typedef Il2CppObject *(*FindTilesInRangeFn)(
        Il2CppObject *self, Vector2 pos, const MethodInfo *method);
    typedef Il2CppObject *(*GetRangeFn)(
        Il2CppObject *self, const MethodInfo *method);

    struct SelectorRangeOverride
    {
        Il2CppObject *selector;
        Il2CppObject *originalRange;
        Il2CppObject *globalRange;
    };
    const int kMaxSelectorRangeOverrides = 512;
    SelectorRangeOverride g_selectorRangeOverrides[kMaxSelectorRangeOverrides] = {};
    int g_selectorRangeOverrideCount = 0;

    Il2CppClass *g_characterClass = nullptr;
    Il2CppClass *g_basicAttackClass = nullptr;
    Il2CppClass *g_rangeSelectorClass = nullptr;
    Il2CppClass *g_targetSelectorClass = nullptr;
    Il2CppClass *g_globalRangeClass = nullptr;
    FieldInfo *g_selectorRangeField = nullptr;
    void *volatile g_originalGetAttackTime = nullptr;
    volatile LONG g_attackSpeedPercent = 100;
    volatile LONG g_attackTimeHookInstalled = 0;
    void *volatile g_originalGetSp = nullptr;
    void *volatile g_originalGetSpRatio = nullptr;
    void *volatile g_originalSetSpInternal = nullptr;
    void *volatile g_originalSpControllerIsFull = nullptr;
    volatile LONG g_skillFullEnabled = 0;
    volatile LONG g_skillFullHookInstalled = 0;
    Il2CppClass *g_spControllerClass = nullptr;
    FieldInfo *g_entityMaxSpField = nullptr;
    FieldInfo *g_spControllerOwnerField = nullptr;
    Il2CppClass *g_deckCardClass = nullptr;
    Il2CppClass *g_characterCardClass = nullptr;
    FieldInfo *g_cardRespawnTimerField = nullptr;
    FieldInfo *g_timerRemainingTimeField = nullptr;
    void *volatile g_originalCardOnTick = nullptr;
    volatile LONG g_deployCooldownHookInstalled = 0;
    volatile LONG g_instantDeployEnabled = 0;
    void *volatile g_originalWaitForPostDelay = nullptr;
    volatile LONG g_waveDelayHookInstalled = 0;
    volatile LONG g_skipWaveDelayEnabled = 0;
    void *volatile g_originalDealWave = nullptr;
    void *volatile g_originalDealFragment = nullptr;
    void *volatile g_originalDealBranchPhase = nullptr;
    volatile LONG g_spawnTimingHooksInstalled = 0;
    Il2CppClass *g_actionDataClass = nullptr;
    Il2CppClass *g_fragmentDataClass = nullptr;
    Il2CppClass *g_waveDataClass = nullptr;
    Il2CppClass *g_branchPhaseDataClass = nullptr;
    MethodInfo *g_actionDataDuplicateMethod = nullptr;
    MethodInfo *g_fragmentDataDuplicateMethod = nullptr;
    MethodInfo *g_waveDataDuplicateMethod = nullptr;
    MethodInfo *g_branchPhaseDataDuplicateMethod = nullptr;
    FieldInfo *g_actionTypeField = nullptr;
    FieldInfo *g_actionPreDelayField = nullptr;
    FieldInfo *g_actionIntervalField = nullptr;
    FieldInfo *g_fragmentPreDelayField = nullptr;
    FieldInfo *g_fragmentActionsField = nullptr;
    FieldInfo *g_wavePreDelayField = nullptr;
    FieldInfo *g_wavePostDelayField = nullptr;
    FieldInfo *g_waveFragmentsField = nullptr;
    FieldInfo *g_branchPhasePreDelayField = nullptr;
    FieldInfo *g_branchPhaseActionsField = nullptr;
    void *volatile g_originalSetBattleCost = nullptr;
    volatile LONG g_maxDeployCostEnabled = 0;
    volatile LONG g_maxDeployCostHookInstalled = 0;
    Il2CppClass *g_battleCostManagerClass = nullptr;
    Il2CppClass *g_battleControllerClass = nullptr;
    FieldInfo *g_costManagerControllerField = nullptr;
    MethodInfo *g_battleControllerPlayerSideGetter = nullptr;
    MethodInfo *g_costManagerGetMaxCost = nullptr;
    FieldInfo *g_battleControllerPlayerSideField = nullptr;
    void *volatile g_originalGetLifePoint = nullptr;
    void *volatile g_originalGetMaxLifePoint = nullptr;
    void *volatile g_originalSetLifePoint = nullptr;
    volatile LONG g_objectiveLifeEnabled = 0;
    volatile LONG g_objectiveLifeHooksInstalled = 0;
    void *volatile g_originalGetMaxHp = nullptr;
    void *volatile g_originalGetInitHp = nullptr;
    volatile LONG g_hpMultiplier = 1;
    volatile LONG g_hpHooksInstalled = 0;
    void *volatile g_originalCalculateDamageNoEvent = nullptr;
    volatile LONG g_damageMultiplier = 1;
    volatile LONG g_damageHookInstalled = 0;
    void *volatile g_originalIsInHitRange = nullptr;
    void *volatile g_originalCheckTargetInOriginRange = nullptr;
    void *volatile g_originalRangeSelectorCheckTargetIn = nullptr;
    void *volatile g_originalFindTargetsInRange = nullptr;
    void *volatile g_originalFindTargetsAtLocatable = nullptr;
    void *volatile g_originalFindTilesInRange = nullptr;
    void *volatile g_originalGetRange = nullptr;
    volatile LONG g_globalAttackEnabled = 0;
    volatile LONG g_unitHitRangeHookInstalled = 0;
    volatile LONG g_attackSelectorRangeHookInstalled = 0;
    volatile LONG g_attackSelectorCheckHookInstalled = 0;
    volatile LONG g_attackSelectorSearchHookInstalled = 0;
    volatile LONG g_attackSelectorTilesHookInstalled = 0;
    volatile LONG g_attackSelectorGetRangeHookInstalled = 0;
    Il2CppClass *g_enemyClass = nullptr;
    Il2CppClass *g_entityClass = nullptr;
    Il2CppClass *g_modifierClass = nullptr;
    MethodInfo *g_enemyIsAliveMethod = nullptr;
    MethodInfo *g_enemyIsLocatedMethod = nullptr;
    MethodInfo *g_enemyGetMaxHpMethod = nullptr;
    MethodInfo *g_modifierFactoryMethod = nullptr;
    MethodInfo *g_entityApplyModifierMethod = nullptr;
    MethodInfo *g_entitySetHpInternalMethod = nullptr;
    MethodInfo *g_entitySetHpDirectlyMethod = nullptr;
    volatile LONG g_fullMapDamageReady = 0;
    volatile LONG g_fullMapDamageEnabled = 0;
    volatile LONG g_fullMapDamageTaskPending = 0;
    volatile LONG g_fullMapDamageLastEnumerated = 0;
    volatile LONG g_fullMapDamageLastModifiersApplied = 0;
    volatile LONG g_fullMapDamageLastKilled = 0;

    int g_cfgAttackSpeedPercent = 100;
    int g_cfgDamageMultiplier = 1;
    int g_cfgHpMultiplier = 1;
    int g_cfgGlobalAttack = 0;
    int g_cfgFullMapDamage = 0;
    int g_cfgSkillFull = 0;
    int g_cfgInstantDeploy = 0;
    int g_cfgSkipWaveDelay = 0;
    int g_cfgMaxDeployCost = 0;
    int g_cfgObjectiveLife = 0;

    ArkCfgItem g_featureConfigItems[] = {
        { "combat.attack_speed_percent", nullptr, CFG_INT, &g_cfgAttackSpeedPercent, 25, 2000, 25, nullptr, 0, nullptr },
        { "combat.damage_multiplier", nullptr, CFG_INT, &g_cfgDamageMultiplier, 1, 100000, 1, nullptr, 0, nullptr },
        { "combat.hp_multiplier", nullptr, CFG_INT, &g_cfgHpMultiplier, 1, 100, 1, nullptr, 0, nullptr },
        { "combat.global_attack", nullptr, CFG_BOOL, &g_cfgGlobalAttack, 0, 1, 1, nullptr, 0, nullptr },
        { "combat.full_map_damage", nullptr, CFG_BOOL, &g_cfgFullMapDamage, 0, 1, 1, nullptr, 0, nullptr },
        { "combat.skill_full", nullptr, CFG_BOOL, &g_cfgSkillFull, 0, 1, 1, nullptr, 0, nullptr },
        { "combat.instant_deploy", nullptr, CFG_BOOL, &g_cfgInstantDeploy, 0, 1, 1, nullptr, 0, nullptr },
        { "combat.skip_wave_delay", nullptr, CFG_BOOL, &g_cfgSkipWaveDelay, 0, 1, 1, nullptr, 0, nullptr },
        { "combat.max_deploy_cost", nullptr, CFG_BOOL, &g_cfgMaxDeployCost, 0, 1, 1, nullptr, 0, nullptr },
        { "combat.objective_life", nullptr, CFG_BOOL, &g_cfgObjectiveLife, 0, 1, 1, nullptr, 0, nullptr },
    };
}

static Il2CppClass *FindNestedClass(Il2CppClass *parent, const char *name)
{
    Il2CppApi &api = ir::Api();
    if (!parent || !name || !api.il2cpp_class_get_nested_types ||
        !api.il2cpp_class_get_name)
        return nullptr;

    void *iter = nullptr;
    Il2CppClass *nested = nullptr;
    while ((nested = api.il2cpp_class_get_nested_types(parent, &iter)) != nullptr)
    {
        const char *nestedName = api.il2cpp_class_get_name(nested);
        if (nestedName && strcmp(nestedName, name) == 0)
            return nested;
    }
    return nullptr;
}

static FieldInfo *FindFieldInHierarchy(Il2CppClass *klass, const char *name)
{
    Il2CppApi &api = ir::Api();
    if (!klass || !name || !api.il2cpp_class_get_field_from_name ||
        !api.il2cpp_class_get_parent)
        return nullptr;

    while (klass)
    {
        FieldInfo *field = api.il2cpp_class_get_field_from_name(klass, name);
        if (field)
            return field;
        klass = api.il2cpp_class_get_parent(klass);
    }
    return nullptr;
}

static void *HookClassMethod(
    Il2CppClass *klass, const char *name, int argsCount, void *detour)
{
    Il2CppApi &api = ir::Api();
    if (!klass || !name || !detour || !api.il2cpp_class_get_method_from_name)
        return nullptr;

    MethodInfo *method = api.il2cpp_class_get_method_from_name(
        klass, name, argsCount);
    if (!method)
        return nullptr;

    void *target = ((MethodInfoHeader *)method)->methodPointer;
    return target ? ih::Detour(target, detour) : nullptr;
}

static void HookCardOnTick(
    Il2CppObject *self, FixedPoint deltaTime, const MethodInfo *method)
{
    CardOnTickFn original =
        (CardOnTickFn)InterlockedCompareExchangePointer(
            &g_originalCardOnTick, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (CardOnTickFn)InterlockedCompareExchangePointer(
            &g_originalCardOnTick, nullptr, nullptr);
    }

    original(self, deltaTime, method);

    if (self && InterlockedCompareExchange(&g_instantDeployEnabled, 0, 0) &&
        g_characterCardClass && g_cardRespawnTimerField &&
        g_timerRemainingTimeField)
    {
        Il2CppApi &api = ir::Api();
        Il2CppClass *cardClass = api.il2cpp_object_get_class
            ? api.il2cpp_object_get_class(self) : nullptr;
        bool isCharacterCard = false;
        while (cardClass && api.il2cpp_class_get_parent)
        {
            if (cardClass == g_characterCardClass)
            {
                isCharacterCard = true;
                break;
            }
            cardClass = api.il2cpp_class_get_parent(cardClass);
        }

        if (isCharacterCard && api.il2cpp_field_get_value &&
            api.il2cpp_field_set_value)
        {
            Il2CppObject *timer = nullptr;
            api.il2cpp_field_get_value(self, g_cardRespawnTimerField, &timer);
            if (timer)
            {
                FixedPoint zero = {};
                api.il2cpp_field_set_value(timer, g_timerRemainingTimeField, &zero);
            }
        }
    }

}

static Il2CppObject *HookWaitForPostDelay(
    Il2CppObject *self, Il2CppObject *wave, const MethodInfo *method)
{
    WaitForPostDelayFn original = (WaitForPostDelayFn)
        InterlockedCompareExchangePointer(
            &g_originalWaitForPostDelay, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (WaitForPostDelayFn)InterlockedCompareExchangePointer(
            &g_originalWaitForPostDelay, nullptr, nullptr);
    }

    if (InterlockedCompareExchange(&g_skipWaveDelayEnabled, 0, 0))
        return nullptr;
    return original(self, wave, method);
}

static Il2CppObject *DuplicateManagedObject(
    Il2CppObject *source, MethodInfo *duplicateMethod)
{
    Il2CppApi &api = ir::Api();
    if (!source || !duplicateMethod || !api.il2cpp_runtime_invoke)
        return nullptr;

    Il2CppException *exception = nullptr;
    Il2CppObject *copy = api.il2cpp_runtime_invoke(
        duplicateMethod, source, nullptr, &exception);
    return exception ? nullptr : copy;
}

static bool SetIteratorObjectField(
    Il2CppObject *iterator, const char *fieldName, Il2CppObject *value)
{
    Il2CppApi &api = ir::Api();
    if (!iterator || !fieldName || !value || !api.il2cpp_object_get_class ||
        !api.il2cpp_field_set_value_object)
        return false;

    Il2CppClass *iteratorClass = api.il2cpp_object_get_class(iterator);
    FieldInfo *field = FindFieldInHierarchy(iteratorClass, fieldName);
    if (!field)
        return false;

    api.il2cpp_field_set_value_object(iterator, field, value);
    return true;
}

static Il2CppObject *GetObjectFieldValue(
    Il2CppObject *object, FieldInfo *field)
{
    Il2CppApi &api = ir::Api();
    if (!object || !field || !api.il2cpp_field_get_value)
        return nullptr;

    Il2CppObject *value = nullptr;
    api.il2cpp_field_get_value(object, field, &value);
    return value;
}

static void ClearSpawnActionDelays(Il2CppObject *action)
{
    Il2CppApi &api = ir::Api();
    if (!action || !g_actionTypeField || !g_actionPreDelayField ||
        !g_actionIntervalField || !api.il2cpp_field_get_value ||
        !api.il2cpp_field_set_value)
        return;

    int actionType = -1;
    api.il2cpp_field_get_value(action, g_actionTypeField, &actionType);
    if (actionType != 0) // LevelData.WaveData.FragmentData.ActionData.SPAWN
        return;

    float zero = 0.0f;
    api.il2cpp_field_set_value(action, g_actionPreDelayField, &zero);
    api.il2cpp_field_set_value(action, g_actionIntervalField, &zero);
}

static void ClearSpawnActionArray(
    Il2CppObject *owner, FieldInfo *actionsField)
{
    Il2CppApi &api = ir::Api();
    if (!owner || !actionsField || !api.il2cpp_array_length)
        return;

    Il2CppObject *array = GetObjectFieldValue(owner, actionsField);
    if (!array)
        return;

    const uint32_t count = api.il2cpp_array_length((_Il2CppArray *)array);
    Il2CppArray<Il2CppObject *> *actions =
        (Il2CppArray<Il2CppObject *> *)array;
    for (uint32_t i = 0; i < count; ++i)
        ClearSpawnActionDelays(actions->data[i]);
}

static void ClearFragmentSpawnDelays(Il2CppObject *fragment)
{
    Il2CppApi &api = ir::Api();
    if (!fragment || !g_fragmentPreDelayField || !api.il2cpp_field_set_value)
        return;

    float zero = 0.0f;
    api.il2cpp_field_set_value(fragment, g_fragmentPreDelayField, &zero);
    ClearSpawnActionArray(fragment, g_fragmentActionsField);
}

static void ClearWaveSpawnDelays(Il2CppObject *wave)
{
    Il2CppApi &api = ir::Api();
    if (!wave || !api.il2cpp_field_set_value)
        return;

    float zero = 0.0f;
    if (g_wavePreDelayField)
        api.il2cpp_field_set_value(wave, g_wavePreDelayField, &zero);
    if (g_wavePostDelayField)
        api.il2cpp_field_set_value(wave, g_wavePostDelayField, &zero);
    if (!g_waveFragmentsField || !api.il2cpp_array_length)
        return;

    Il2CppObject *array = GetObjectFieldValue(wave, g_waveFragmentsField);
    if (!array)
        return;

    const uint32_t count = api.il2cpp_array_length((_Il2CppArray *)array);
    Il2CppArray<Il2CppObject *> *fragments =
        (Il2CppArray<Il2CppObject *> *)array;
    for (uint32_t i = 0; i < count; ++i)
        ClearFragmentSpawnDelays(fragments->data[i]);
}

static void ClearBranchPhaseSpawnDelays(Il2CppObject *phase)
{
    Il2CppApi &api = ir::Api();
    if (!phase || !api.il2cpp_field_set_value)
        return;

    float zero = 0.0f;
    if (g_branchPhasePreDelayField)
        api.il2cpp_field_set_value(phase, g_branchPhasePreDelayField, &zero);
    ClearSpawnActionArray(phase, g_branchPhaseActionsField);
}

static Il2CppObject *HookDealWave(
    Il2CppObject *self, Il2CppObject *wave, Il2CppObject *nextWave,
    const MethodInfo *method)
{
    DealWaveFn original = (DealWaveFn)InterlockedCompareExchangePointer(
        &g_originalDealWave, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (DealWaveFn)InterlockedCompareExchangePointer(
            &g_originalDealWave, nullptr, nullptr);
    }

    Il2CppObject *iterator = original(self, wave, nextWave, method);
    if (!iterator || !InterlockedCompareExchange(&g_skipWaveDelayEnabled, 0, 0))
        return iterator;

    Il2CppObject *waveCopy = DuplicateManagedObject(
        wave, g_waveDataDuplicateMethod);
    if (waveCopy)
    {
        ClearWaveSpawnDelays(waveCopy);
        SetIteratorObjectField(iterator, "wave", waveCopy);
    }

    Il2CppObject *nextWaveCopy = DuplicateManagedObject(
        nextWave, g_waveDataDuplicateMethod);
    if (nextWaveCopy)
    {
        ClearWaveSpawnDelays(nextWaveCopy);
        SetIteratorObjectField(iterator, "nextWave", nextWaveCopy);
    }
    return iterator;
}

static Il2CppObject *HookDealFragment(
    Il2CppObject *self, Il2CppObject *fragment, const MethodInfo *method)
{
    DealFragmentFn original = (DealFragmentFn)InterlockedCompareExchangePointer(
        &g_originalDealFragment, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (DealFragmentFn)InterlockedCompareExchangePointer(
            &g_originalDealFragment, nullptr, nullptr);
    }

    Il2CppObject *iterator = original(self, fragment, method);
    if (!iterator || !InterlockedCompareExchange(&g_skipWaveDelayEnabled, 0, 0))
        return iterator;

    Il2CppObject *fragmentCopy = DuplicateManagedObject(
        fragment, g_fragmentDataDuplicateMethod);
    if (fragmentCopy)
    {
        ClearFragmentSpawnDelays(fragmentCopy);
        SetIteratorObjectField(iterator, "fragment", fragmentCopy);
    }
    return iterator;
}

static Il2CppObject *HookDealBranchPhase(
    Il2CppObject *scheduler, Il2CppObject *phase,
    Il2CppObject *handler, Il2CppObject *enemyMap,
    Il2CppObject *actionExecutors, Il2CppObject *actionValidator,
    Il2CppObject *branchId, bool blockGameFinish,
    Il2CppObject *actionBlockTimer, const MethodInfo *method)
{
    DealBranchPhaseFn original =
        (DealBranchPhaseFn)InterlockedCompareExchangePointer(
            &g_originalDealBranchPhase, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (DealBranchPhaseFn)InterlockedCompareExchangePointer(
            &g_originalDealBranchPhase, nullptr, nullptr);
    }

    Il2CppObject *iterator = original(
        scheduler, phase, handler, enemyMap, actionExecutors,
        actionValidator, branchId, blockGameFinish, actionBlockTimer, method);
    if (!iterator || !InterlockedCompareExchange(&g_skipWaveDelayEnabled, 0, 0))
        return iterator;

    Il2CppObject *phaseCopy = DuplicateManagedObject(
        phase, g_branchPhaseDataDuplicateMethod);
    if (phaseCopy)
    {
        ClearBranchPhaseSpawnDelays(phaseCopy);
        SetIteratorObjectField(iterator, "phase", phaseCopy);
    }
    return iterator;
}

static int HookSetBattleCost(
    Il2CppObject *self, int value, int side, const MethodInfo *method)
{
    SetBattleCostFn original = (SetBattleCostFn)
        InterlockedCompareExchangePointer(
            &g_originalSetBattleCost, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (SetBattleCostFn)InterlockedCompareExchangePointer(
            &g_originalSetBattleCost, nullptr, nullptr);
    }

    if (!InterlockedCompareExchange(&g_maxDeployCostEnabled, 0, 0) ||
        !self || !g_costManagerControllerField ||
        !g_battleControllerPlayerSideGetter || !g_costManagerGetMaxCost)
        return original(self, value, side, method);

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_field_get_value || !api.il2cpp_runtime_invoke ||
        !api.il2cpp_object_unbox)
        return original(self, value, side, method);

    Il2CppObject *controller = nullptr;
    api.il2cpp_field_get_value(
        self, g_costManagerControllerField, &controller);
    if (!controller)
        return original(self, value, side, method);

    Il2CppException *exception = nullptr;
    Il2CppObject *playerSideResult = api.il2cpp_runtime_invoke(
        g_battleControllerPlayerSideGetter, controller, nullptr, &exception);
    void *playerSideData = playerSideResult
        ? api.il2cpp_object_unbox(playerSideResult) : nullptr;
    if (exception || !playerSideData || *(int *)playerSideData != side)
        return original(self, value, side, method);

    void *maxCostArgs[] = { &side };
    exception = nullptr;
    Il2CppObject *maxCostResult = api.il2cpp_runtime_invoke(
        g_costManagerGetMaxCost, self, maxCostArgs, &exception);
    void *maxCostData = maxCostResult
        ? api.il2cpp_object_unbox(maxCostResult) : nullptr;
    if (exception || !maxCostData)
        return original(self, value, side, method);

    value = *(int *)maxCostData;
    return original(self, value, side, method);
}

static bool IsBattleControllerPlayerSide(Il2CppObject *self, int side)
{
    if (!self || !g_battleControllerPlayerSideField ||
        !ir::Api().il2cpp_field_get_value)
        return false;

    int playerSide = 0;
    ir::Api().il2cpp_field_get_value(
        self, g_battleControllerPlayerSideField, &playerSide);
    return playerSide == side;
}

static int HookGetLifePoint(
    Il2CppObject *self, int side, const MethodInfo *method)
{
    GetLifePointFn original = (GetLifePointFn)InterlockedCompareExchangePointer(
        &g_originalGetLifePoint, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetLifePointFn)InterlockedCompareExchangePointer(
            &g_originalGetLifePoint, nullptr, nullptr);
    }

    if (InterlockedCompareExchange(&g_objectiveLifeEnabled, 0, 0) &&
        IsBattleControllerPlayerSide(self, side))
        return 999;

    return original(self, side, method);
}

static int HookGetMaxLifePoint(
    Il2CppObject *self, const MethodInfo *method)
{
    GetMaxLifePointFn original = (GetMaxLifePointFn)
        InterlockedCompareExchangePointer(
            &g_originalGetMaxLifePoint, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetMaxLifePointFn)InterlockedCompareExchangePointer(
            &g_originalGetMaxLifePoint, nullptr, nullptr);
    }

    if (InterlockedCompareExchange(&g_objectiveLifeEnabled, 0, 0))
        return 999;
    return original(self, method);
}

static void HookSetLifePoint(
    Il2CppObject *self, int value, int side, bool force,
    const MethodInfo *method)
{
    SetLifePointFn original = (SetLifePointFn)InterlockedCompareExchangePointer(
        &g_originalSetLifePoint, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (SetLifePointFn)InterlockedCompareExchangePointer(
            &g_originalSetLifePoint, nullptr, nullptr);
    }

    if (InterlockedCompareExchange(&g_objectiveLifeEnabled, 0, 0) &&
        IsBattleControllerPlayerSide(self, side))
    {
        value = 999;
        force = true;
    }
    original(self, value, side, force, method);
}

namespace
{
    struct GameModifier
    {
        unsigned char data[0x88];
    };

    static_assert(sizeof(GameModifier) == 0x88, "Modifier layout changed");

    const int kMaxFullMapDamageEnemies = 2048;

    static bool ReadEnemyAlive(Il2CppObject *enemy, bool *alive)
    {
        Il2CppApi &api = ir::Api();
        Il2CppException *exception = nullptr;
        Il2CppObject *result = api.il2cpp_runtime_invoke(
            g_enemyIsAliveMethod, enemy, nullptr, &exception);
        void *value = result ? api.il2cpp_object_unbox(result) : nullptr;
        if (exception || !value)
            return false;

        *alive = *(bool *)value;
        return true;
    }

    static void ApplyFullMapDamage(void *ud)
    {
        (void)ud;
        InterlockedExchange(&g_fullMapDamageTaskPending, 0);
        if (!InterlockedCompareExchange(&g_fullMapDamageEnabled, 0, 0))
            return;

        InterlockedExchange(&g_fullMapDamageLastEnumerated, 0);
        InterlockedExchange(&g_fullMapDamageLastModifiersApplied, 0);
        InterlockedExchange(&g_fullMapDamageLastKilled, 0);

        Il2CppObject *objects[kMaxFullMapDamageEnemies] = {};
        unsigned int handles[kMaxFullMapDamageEnemies] = {};
        const int count = ArkGcEnumObjects(
            g_enemyClass, objects, kMaxFullMapDamageEnemies, 1);
        if (count <= 0)
            return;

        for (int i = 0; i < count; ++i)
        {
            handles[i] = ArkGcPin(objects[i]);
        }

        Il2CppApi &api = ir::Api();
        int modifierCount = 0;
        int killedCount = 0;
        for (int i = 0; i < count; ++i)
        {
            Il2CppObject *enemy = ArkGcTarget(handles[i]);
            if (!enemy)
                continue;

            bool alive = false;
            if (!ReadEnemyAlive(enemy, &alive) || !alive)
                continue;

            Il2CppException *exception = nullptr;
            Il2CppObject *locatedResult = api.il2cpp_runtime_invoke(
                g_enemyIsLocatedMethod, enemy, nullptr, &exception);
            void *locatedData = locatedResult
                ? api.il2cpp_object_unbox(locatedResult) : nullptr;
            if (exception || !locatedData || !*(bool *)locatedData)
                continue;

            exception = nullptr;
            Il2CppObject *maxHpResult = api.il2cpp_runtime_invoke(
                g_enemyGetMaxHpMethod, enemy, nullptr, &exception);
            void *maxHpData = maxHpResult
                ? api.il2cpp_object_unbox(maxHpResult) : nullptr;
            if (exception || !maxHpData)
                continue;

            FixedPoint maxHp = {};
            memcpy(&maxHp, maxHpData, sizeof(maxHp));
            if (maxHp.serializedValue <= 0)
                continue;

            int damageType = 3;       // DamageType.PURE
            int applyWay = 3;         // SourceApplyWay.ALL
            int attackType = 4;       // Modifier.SourceAttackType.BUFF
            Il2CppObject *source = nullptr;
            Il2CppObject *target = enemy;
            FixedPoint originAtk = maxHp;
            void *factoryArgs[] = {
                &maxHp, &damageType, &applyWay, &source, &target,
                &attackType, &originAtk
            };
            exception = nullptr;
            Il2CppObject *boxedModifier = api.il2cpp_runtime_invoke(
                g_modifierFactoryMethod, nullptr, factoryArgs, &exception);
            if (exception || !boxedModifier)
                continue;

            void *modifierData = api.il2cpp_object_unbox(boxedModifier);
            if (!modifierData)
                continue;
            GameModifier modifier = {};
            memcpy(modifier.data, modifierData, sizeof(modifier));

            // Flags bypass damage recalculation, unhurtable checks, and death prevention.
            const int sharedFlags = 8 | 16 | 8192 | 32768;
            memcpy(modifier.data + 0x2C, &sharedFlags, sizeof(sharedFlags));

            bool force = true;
            void *applyArgs[] = { &modifier, &force };
            exception = nullptr;
            Il2CppObject *applyResult = api.il2cpp_runtime_invoke(
                g_entityApplyModifierMethod, enemy, applyArgs, &exception);
            void *applyData = applyResult
                ? api.il2cpp_object_unbox(applyResult) : nullptr;
            bool applied = !exception && applyData && *(bool *)applyData;
            if (applied)
                ++modifierCount;

            bool aliveKnown = ReadEnemyAlive(enemy, &alive);
            if ((!aliveKnown || alive) && g_entitySetHpInternalMethod)
            {
                FixedPoint zeroHp = {};
                bool forceHpChange = true;
                bool noSource = true;
                bool skipReborn = true;
                void *setHpArgs[] = {
                    &zeroHp, &forceHpChange, &noSource, &skipReborn
                };
                exception = nullptr;
                api.il2cpp_runtime_invoke(
                    g_entitySetHpInternalMethod, enemy, setHpArgs, &exception);
                aliveKnown = ReadEnemyAlive(enemy, &alive);
            }

            if (!aliveKnown || alive)
            {
                FixedPoint zeroHp = {};
                void *setHpArgs[] = { &zeroHp };
                exception = nullptr;
                api.il2cpp_runtime_invoke(
                    g_entitySetHpDirectlyMethod, enemy, setHpArgs, &exception);
                aliveKnown = ReadEnemyAlive(enemy, &alive);
            }

            if (aliveKnown && !alive)
                ++killedCount;
        }

        for (int i = 0; i < count; ++i)
            ArkGcUnpin(handles[i]);

        InterlockedExchange(&g_fullMapDamageLastEnumerated, count);
        InterlockedExchange(&g_fullMapDamageLastModifiersApplied, modifierCount);
        InterlockedExchange(&g_fullMapDamageLastKilled, killedCount);
    }
}

static FixedPoint ScaleFixedPoint(FixedPoint value, LONG multiplier)
{
    if (multiplier <= 1)
        return value;

    if (value.serializedValue > 0 &&
        value.serializedValue > LLONG_MAX / multiplier)
        value.serializedValue = LLONG_MAX;
    else if (value.serializedValue < 0 &&
             value.serializedValue < LLONG_MIN / multiplier)
        value.serializedValue = LLONG_MIN;
    else
        value.serializedValue *= multiplier;
    return value;
}

static bool IsCharacterEntity(Il2CppObject *self)
{
    if (!self || !g_characterClass)
        return false;

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_object_get_class || !api.il2cpp_class_get_parent)
        return false;

    Il2CppClass *klass = api.il2cpp_object_get_class(self);
    while (klass)
    {
        if (klass == g_characterClass)
            return true;
        klass = api.il2cpp_class_get_parent(klass);
    }
    return false;
}

static FixedPoint FixedPointFromInt(int value)
{
    FixedPoint result = {};
    result.serializedValue = (int64_t)value * (1LL << 32);
    return result;
}

static bool ReadEntityMaxSp(Il2CppObject *self, FixedPoint *outValue)
{
    if (!self || !outValue || !g_entityMaxSpField ||
        !ir::Api().il2cpp_field_get_value)
        return false;

    int maxSp = 0;
    ir::Api().il2cpp_field_get_value(self, g_entityMaxSpField, &maxSp);
    if (maxSp <= 0)
        return false;

    *outValue = FixedPointFromInt(maxSp);
    return true;
}

static bool IsSkillFullTarget(Il2CppObject *self)
{
    return InterlockedCompareExchange(&g_skillFullEnabled, 0, 0) != 0 &&
        IsCharacterEntity(self);
}

static bool IsCharacterSpController(Il2CppObject *self)
{
    if (!self || !g_spControllerOwnerField ||
        !ir::Api().il2cpp_field_get_value)
        return false;

    Il2CppObject *owner = nullptr;
    ir::Api().il2cpp_field_get_value(self, g_spControllerOwnerField, &owner);
    return IsCharacterEntity(owner);
}

static FixedPoint HookGetSp(Il2CppObject *self, const MethodInfo *method)
{
    GetFixedPointFn original = (GetFixedPointFn)InterlockedCompareExchangePointer(
        &g_originalGetSp, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetFixedPointFn)InterlockedCompareExchangePointer(
            &g_originalGetSp, nullptr, nullptr);
    }

    FixedPoint sp = original(self, method);
    FixedPoint maxSp = {};
    if (IsSkillFullTarget(self) && ReadEntityMaxSp(self, &maxSp))
        return maxSp;
    return sp;
}

static FixedPoint HookGetSpRatio(Il2CppObject *self, const MethodInfo *method)
{
    GetFixedPointFn original = (GetFixedPointFn)InterlockedCompareExchangePointer(
        &g_originalGetSpRatio, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetFixedPointFn)InterlockedCompareExchangePointer(
            &g_originalGetSpRatio, nullptr, nullptr);
    }

    FixedPoint ratio = original(self, method);
    if (IsSkillFullTarget(self))
        return FixedPointFromInt(1);
    return ratio;
}

static bool HookSetSpInternal(
    Il2CppObject *self, FixedPoint value, bool force, const MethodInfo *method)
{
    SetSpInternalFn original = (SetSpInternalFn)InterlockedCompareExchangePointer(
        &g_originalSetSpInternal, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (SetSpInternalFn)InterlockedCompareExchangePointer(
            &g_originalSetSpInternal, nullptr, nullptr);
    }

    FixedPoint maxSp = {};
    if (IsSkillFullTarget(self) && ReadEntityMaxSp(self, &maxSp))
        value = maxSp;
    return original(self, value, force, method);
}

static bool HookSpControllerIsFull(
    Il2CppObject *self, const MethodInfo *method)
{
    GetBoolFn original = (GetBoolFn)InterlockedCompareExchangePointer(
        &g_originalSpControllerIsFull, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetBoolFn)InterlockedCompareExchangePointer(
            &g_originalSpControllerIsFull, nullptr, nullptr);
    }

    if (InterlockedCompareExchange(&g_skillFullEnabled, 0, 0) &&
        IsCharacterSpController(self))
        return true;
    return original(self, method);
}

static bool IsBasicAttackSelector(Il2CppObject *selector)
{
    if (!selector || !g_characterClass || !g_basicAttackClass)
        return false;

    Il2CppObject *owner = nullptr;
    Il2CppObject *ability = nullptr;
    const unsigned char *selectorBytes = (const unsigned char *)selector;
    memcpy(&owner, selectorBytes + 0x20, sizeof(owner));
    memcpy(&ability, selectorBytes + 0x28, sizeof(ability));
    if (!IsCharacterEntity(owner) || !ability)
        return false;

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_object_get_class || !api.il2cpp_class_get_parent)
        return false;

    Il2CppClass *klass = api.il2cpp_object_get_class(ability);
    while (klass)
    {
        if (klass == g_basicAttackClass)
            return true;
        klass = api.il2cpp_class_get_parent(klass);
    }
    return false;
}

static Il2CppObject *ReadSelectorRange(Il2CppObject *selector)
{
    Il2CppObject *range = nullptr;
    if (selector)
        memcpy(&range, (const unsigned char *)selector + 0x30, sizeof(range));
    return range;
}

static void WriteSelectorRange(Il2CppObject *selector, Il2CppObject *range)
{
    if (!selector || !range)
        return;

    if (g_selectorRangeField && ir::Api().il2cpp_field_set_value_object)
        ir::Api().il2cpp_field_set_value_object(
            selector, g_selectorRangeField, range);
    else
        memcpy((unsigned char *)selector + 0x30, &range, sizeof(range));
}

static SelectorRangeOverride *FindSelectorRangeOverride(Il2CppObject *selector)
{
    for (int i = 0; i < g_selectorRangeOverrideCount; ++i)
    {
        if (g_selectorRangeOverrides[i].selector == selector)
            return &g_selectorRangeOverrides[i];
    }
    return nullptr;
}

static Il2CppObject *CreateGlobalRange(Il2CppObject *sourceRange)
{
    Il2CppApi &api = ir::Api();
    if (!sourceRange || !g_globalRangeClass ||
        !api.il2cpp_class_get_method_from_name ||
        !api.il2cpp_class_get_methods || !api.il2cpp_method_get_name ||
        !api.il2cpp_method_get_param_count || !api.il2cpp_method_get_param ||
        !api.il2cpp_class_from_il2cpp_type || !api.il2cpp_class_get_name ||
        !api.il2cpp_class_get_namespace ||
        !api.il2cpp_runtime_invoke || !api.il2cpp_class_get_type ||
        !api.il2cpp_type_get_object || !api.il2cpp_class_get_parent ||
        !api.il2cpp_class_get_image || !api.il2cpp_class_from_name ||
        !api.il2cpp_object_get_class)
        return nullptr;

    Il2CppClass *sourceClass = api.il2cpp_object_get_class(sourceRange);
    for (Il2CppClass *klass = sourceClass; klass;
         klass = api.il2cpp_class_get_parent(klass))
    {
        if (klass == g_globalRangeClass)
            return sourceRange;
    }

    Il2CppClass *componentClass = nullptr;
    for (Il2CppClass *klass = api.il2cpp_class_get_parent(sourceClass);
         klass; klass = api.il2cpp_class_get_parent(klass))
    {
        const char *name = api.il2cpp_class_get_name(klass);
        const char *namespaze = api.il2cpp_class_get_namespace(klass);
        if (name && namespaze && strcmp(name, "Component") == 0 &&
            strcmp(namespaze, "UnityEngine") == 0)
        {
            componentClass = klass;
            break;
        }
    }
    Il2CppImage *unityImage = componentClass
        ? api.il2cpp_class_get_image(componentClass) : nullptr;
    Il2CppClass *gameObjectClass = unityImage
        ? api.il2cpp_class_from_name(unityImage, "UnityEngine", "GameObject")
        : nullptr;
    if (!componentClass || !gameObjectClass)
        return nullptr;

    MethodInfo *getGameObject = api.il2cpp_class_get_method_from_name(
        componentClass, "get_gameObject", 0);
    MethodInfo *addComponent = nullptr;
    void *iterator = nullptr;
    MethodInfo *candidate = nullptr;
    while ((candidate = api.il2cpp_class_get_methods(gameObjectClass, &iterator)))
    {
        const char *name = api.il2cpp_method_get_name(candidate);
        if (!name || strcmp(name, "AddComponent") != 0 ||
            api.il2cpp_method_get_param_count(candidate) != 1)
            continue;

        Il2CppClass *parameterClass = api.il2cpp_class_from_il2cpp_type(
            api.il2cpp_method_get_param(candidate, 0));
        const char *parameterName = parameterClass
            ? api.il2cpp_class_get_name(parameterClass) : nullptr;
        const char *parameterNamespace = parameterClass
            ? api.il2cpp_class_get_namespace(parameterClass) : nullptr;
        if (parameterName && parameterNamespace &&
            strcmp(parameterName, "Type") == 0 &&
            strcmp(parameterNamespace, "System") == 0)
        {
            addComponent = candidate;
            break;
        }
    }
    if (!getGameObject || !addComponent)
        return nullptr;

    Il2CppException *exception = nullptr;
    Il2CppObject *gameObject = api.il2cpp_runtime_invoke(
        getGameObject, sourceRange, nullptr, &exception);
    if (exception || !gameObject)
        return nullptr;

    Il2CppObject *typeObject = api.il2cpp_type_get_object(
        api.il2cpp_class_get_type(g_globalRangeClass));
    if (!typeObject)
        return nullptr;

    void *addArgs[] = { typeObject };
    exception = nullptr;
    Il2CppObject *globalRange = api.il2cpp_runtime_invoke(
        addComponent, gameObject, addArgs, &exception);
    if (exception || !globalRange)
        return nullptr;

    MethodInfo *reset = api.il2cpp_class_get_method_from_name(
        api.il2cpp_class_get_parent(g_globalRangeClass), "Reset", 2);
    if (reset)
    {
        unsigned char options[0x28] = {};
        void *resetArgs[] = { options, nullptr };
        exception = nullptr;
        api.il2cpp_runtime_invoke(reset, globalRange, resetArgs, &exception);
        if (exception)
            return nullptr;
    }

    return globalRange;
}

static void UpdateSelectorRange(Il2CppObject *selector)
{
    if (!IsBasicAttackSelector(selector))
        return;

    const bool enabled =
        InterlockedCompareExchange(&g_globalAttackEnabled, 0, 0) != 0;
    Il2CppObject *currentRange = ReadSelectorRange(selector);
    if (!currentRange)
        return;

    SelectorRangeOverride *entry = FindSelectorRangeOverride(selector);
    if (!entry)
    {
        if (g_selectorRangeOverrideCount >= kMaxSelectorRangeOverrides)
            return;

        entry = &g_selectorRangeOverrides[g_selectorRangeOverrideCount++];
        entry->selector = selector;
        entry->originalRange = currentRange;
        entry->globalRange = nullptr;
    }
    else if (currentRange != entry->globalRange)
    {
        // The game can reset a selector and replace its range during battle.
        entry->originalRange = currentRange;
        entry->globalRange = nullptr;
    }

    if (!enabled)
    {
        if (entry->globalRange && currentRange == entry->globalRange)
            WriteSelectorRange(selector, entry->originalRange);
        return;
    }

    if (!entry->globalRange)
        entry->globalRange = CreateGlobalRange(entry->originalRange);
    if (entry->globalRange)
        WriteSelectorRange(selector, entry->globalRange);
}

static MethodInfo *FindTargetSearchMethod(
    Il2CppClass *targetSelectorClass, const char *parameterTypeName)
{
    Il2CppApi &api = ir::Api();
    if (!targetSelectorClass || !parameterTypeName ||
        !api.il2cpp_class_get_methods ||
        !api.il2cpp_method_get_name || !api.il2cpp_method_get_param_count ||
        !api.il2cpp_method_get_param || !api.il2cpp_class_from_il2cpp_type ||
        !api.il2cpp_class_get_name)
        return nullptr;

    void *iterator = nullptr;
    MethodInfo *method = nullptr;
    while ((method = api.il2cpp_class_get_methods(targetSelectorClass, &iterator)))
    {
        const char *name = api.il2cpp_method_get_name(method);
        if (!name || strcmp(name, "FindTargets_DISPOSE") != 0 ||
            api.il2cpp_method_get_param_count(method) != 1)
            continue;

        Il2CppClass *parameterClass = api.il2cpp_class_from_il2cpp_type(
            api.il2cpp_method_get_param(method, 0));
        const char *parameterName = parameterClass
            ? api.il2cpp_class_get_name(parameterClass) : nullptr;
        if (parameterName && strcmp(parameterName, parameterTypeName) == 0)
            return method;
    }

    return nullptr;
}

static FixedPoint HookGetAttackTime(Il2CppObject *self, const MethodInfo *method)
{
    GetAttackTimeFn original = (GetAttackTimeFn)InterlockedCompareExchangePointer(
        &g_originalGetAttackTime, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetAttackTimeFn)InterlockedCompareExchangePointer(
            &g_originalGetAttackTime, nullptr, nullptr);
    }

    FixedPoint interval = original(self, method);
    if (!IsCharacterEntity(self))
        return interval;

    LONG percent = InterlockedCompareExchange(&g_attackSpeedPercent, 0, 0);
    if (percent > 0 && percent != 100)
    {
        interval.serializedValue =
            (interval.serializedValue / percent) * 100 +
            (interval.serializedValue % percent) * 100 / percent;
    }
    return interval;
}

static FixedPoint HookGetMaxHp(Il2CppObject *self, const MethodInfo *method)
{
    GetFixedPointFn original = (GetFixedPointFn)InterlockedCompareExchangePointer(
        &g_originalGetMaxHp, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetFixedPointFn)InterlockedCompareExchangePointer(
            &g_originalGetMaxHp, nullptr, nullptr);
    }

    FixedPoint maxHp = original(self, method);
    if (!IsCharacterEntity(self))
        return maxHp;

    LONG multiplier = InterlockedCompareExchange(&g_hpMultiplier, 0, 0);
    return ScaleFixedPoint(maxHp, multiplier);
}

static FixedPoint HookGetInitHp(Il2CppObject *self, const MethodInfo *method)
{
    GetFixedPointFn original = (GetFixedPointFn)InterlockedCompareExchangePointer(
        &g_originalGetInitHp, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetFixedPointFn)InterlockedCompareExchangePointer(
            &g_originalGetInitHp, nullptr, nullptr);
    }

    FixedPoint initHp = original(self, method);
    if (!IsCharacterEntity(self))
        return initHp;

    LONG multiplier = InterlockedCompareExchange(&g_hpMultiplier, 0, 0);
    return ScaleFixedPoint(initHp, multiplier);
}

static FixedPoint HookCalculateDamageNoEvent(
    Il2CppObject *target, Il2CppObject *source, DamageAttackInfo atkInfo, const MethodInfo *method)
{
    CalculateDamageNoEventFn original = (CalculateDamageNoEventFn)InterlockedCompareExchangePointer(
        &g_originalCalculateDamageNoEvent, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (CalculateDamageNoEventFn)InterlockedCompareExchangePointer(
            &g_originalCalculateDamageNoEvent, nullptr, nullptr);
    }

    FixedPoint damage = original(target, source, atkInfo, method);
    if (!IsCharacterEntity(source))
        return damage;

    LONG multiplier = InterlockedCompareExchange(&g_damageMultiplier, 0, 0);
    if (multiplier > 1)
        damage = ScaleFixedPoint(damage, multiplier);
    return damage;
}

static bool HookIsInHitRange(
    Il2CppObject *self, const void *option, const MethodInfo *method)
{
    IsInHitRangeFn original = (IsInHitRangeFn)InterlockedCompareExchangePointer(
        &g_originalIsInHitRange, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (IsInHitRangeFn)InterlockedCompareExchangePointer(
            &g_originalIsInHitRange, nullptr, nullptr);
    }

    if (InterlockedCompareExchange(&g_globalAttackEnabled, 0, 0) &&
        IsCharacterEntity(self) && option)
    {
        // HitRangeOption.purposeMask sits at 0x3C. Only bypass damage range
        // checks, leaving healing and EP range checks to the game.
        uint32_t purposeMask = 0;
        memcpy(&purposeMask, (const unsigned char *)option + 0x3C, sizeof(purposeMask));
        if (purposeMask & (1u | 4u)) // DAMAGE | EP_DAMAGE
            return true;
    }

    return original(self, option, method);
}

static bool HookCheckTargetInOriginRange(
    Il2CppObject *self, Il2CppObject *target, const MethodInfo *method)
{
    CheckTargetInOriginRangeFn original =
        (CheckTargetInOriginRangeFn)InterlockedCompareExchangePointer(
            &g_originalCheckTargetInOriginRange, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (CheckTargetInOriginRangeFn)InterlockedCompareExchangePointer(
            &g_originalCheckTargetInOriginRange, nullptr, nullptr);
    }

    if (target &&
        InterlockedCompareExchange(&g_globalAttackEnabled, 0, 0) &&
        IsBasicAttackSelector(self))
        return true;

    return original(self, target, method);
}

static bool HookRangeSelectorCheckTargetIn(
    Il2CppObject *self, Il2CppObject *target, const MethodInfo *method)
{
    CheckTargetInOriginRangeFn original =
        (CheckTargetInOriginRangeFn)InterlockedCompareExchangePointer(
            &g_originalRangeSelectorCheckTargetIn, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (CheckTargetInOriginRangeFn)InterlockedCompareExchangePointer(
            &g_originalRangeSelectorCheckTargetIn, nullptr, nullptr);
    }

    if (target &&
        InterlockedCompareExchange(&g_globalAttackEnabled, 0, 0) &&
        IsBasicAttackSelector(self))
        return true;

    return original(self, target, method);
}

static Il2CppObject *HookRangeSelectorFindTargets(
    Il2CppObject *self, Vector2 pos, const MethodInfo *method)
{
    FindTargetsInRangeFn original =
        (FindTargetsInRangeFn)InterlockedCompareExchangePointer(
            &g_originalFindTargetsInRange, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (FindTargetsInRangeFn)InterlockedCompareExchangePointer(
            &g_originalFindTargetsInRange, nullptr, nullptr);
    }

    UpdateSelectorRange(self);
    return original(self, pos, method);
}

static Il2CppObject *HookRangeSelectorFindTargetsAtLocatable(
    Il2CppObject *self, Il2CppObject *locate, const MethodInfo *method)
{
    FindTargetsAtLocatableFn original =
        (FindTargetsAtLocatableFn)InterlockedCompareExchangePointer(
            &g_originalFindTargetsAtLocatable, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (FindTargetsAtLocatableFn)InterlockedCompareExchangePointer(
            &g_originalFindTargetsAtLocatable, nullptr, nullptr);
    }

    UpdateSelectorRange(self);
    return original(self, locate, method);
}

static Il2CppObject *HookRangeSelectorFindTiles(
    Il2CppObject *self, Vector2 pos, const MethodInfo *method)
{
    FindTilesInRangeFn original =
        (FindTilesInRangeFn)InterlockedCompareExchangePointer(
            &g_originalFindTilesInRange, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (FindTilesInRangeFn)InterlockedCompareExchangePointer(
            &g_originalFindTilesInRange, nullptr, nullptr);
    }

    UpdateSelectorRange(self);
    return original(self, pos, method);
}

static Il2CppObject *HookRangeSelectorGetRange(
    Il2CppObject *self, const MethodInfo *method)
{
    GetRangeFn original = (GetRangeFn)InterlockedCompareExchangePointer(
        &g_originalGetRange, nullptr, nullptr);
    while (!original)
    {
        SwitchToThread();
        original = (GetRangeFn)InterlockedCompareExchangePointer(
            &g_originalGetRange, nullptr, nullptr);
    }

    UpdateSelectorRange(self);
    return original(self, method);
}

// 渲染线程侧：提交一个请求（只写槽，不执行）
static void PostRequest(ReqKind kind, const char *text)
{
    // ★ 单槽实现：同时只能挂一个未消费的请求。真实项目改成环形数组。
    strncpy(g_req.text, text ? text : "", sizeof(g_req.text) - 1);
    g_req.text[sizeof(g_req.text) - 1] = 0;
    InterlockedExchange(&g_req.kind, (LONG)kind);
    InterlockedIncrement(&g_reqSeq);
}

// 游戏逻辑线程侧：消费一个请求（真正干活的地方）
static void ConsumeRequest()
{
    LONG kind = InterlockedExchange(&g_req.kind, REQ_NONE);
    if (kind == REQ_NONE) return;

    switch (kind)
    {
    case REQ_LOG_HELLO:
        Log("[user] hello from the game logic thread (tid=%lu)",
            (unsigned long)GetCurrentThreadId());
        snprintf(g_lastResult, sizeof(g_lastResult), "已在游戏逻辑线程打了一条日志");
        break;

    case REQ_DUMP_CLASS:
        // ★ 这里跑在游戏逻辑线程，il2cpp 已 attach —— 可以安全做反射调用
        Log("[user] dump 请求：%s", g_req.text);
        ReflectDumpClass(g_req.text, nullptr, 200);
        snprintf(g_lastResult, sizeof(g_lastResult), "已 dump \"%s\"，详见日志",
                 g_req.text);
        break;

    default:
        break;
    }

    InterlockedExchange(&g_hasResult, 1);
    InterlockedIncrement(&g_reqDone);
}

// ================================================================ 扩展点实现

static int ClampFeatureConfig(int value, int minimum, int maximum)
{
    if (value < minimum) return minimum;
    if (value > maximum) return maximum;
    return value;
}

void Mod_RegisterFeatureConfig()
{
    ArkCfgRegister(g_featureConfigItems,
                   (int)(sizeof(g_featureConfigItems) / sizeof(g_featureConfigItems[0])));
}

void Mod_ApplyFeatureConfig()
{
    InterlockedExchange(&g_attackSpeedPercent,
                        ClampFeatureConfig(g_cfgAttackSpeedPercent, 25, 2000));
    InterlockedExchange(&g_damageMultiplier,
                        ClampFeatureConfig(g_cfgDamageMultiplier, 1, 100000));
    InterlockedExchange(&g_hpMultiplier,
                        ClampFeatureConfig(g_cfgHpMultiplier, 1, 100));
    InterlockedExchange(&g_globalAttackEnabled, g_cfgGlobalAttack != 0);
    InterlockedExchange(&g_fullMapDamageEnabled, g_cfgFullMapDamage != 0);
    InterlockedExchange(&g_skillFullEnabled, g_cfgSkillFull != 0);
    InterlockedExchange(&g_instantDeployEnabled, g_cfgInstantDeploy != 0);
    InterlockedExchange(&g_skipWaveDelayEnabled, g_cfgSkipWaveDelay != 0);
    InterlockedExchange(&g_maxDeployCostEnabled, g_cfgMaxDeployCost != 0);
    InterlockedExchange(&g_objectiveLifeEnabled, g_cfgObjectiveLife != 0);
}

void Mod_SyncFeatureConfig()
{
    g_cfgAttackSpeedPercent = (int)InterlockedCompareExchange(
        &g_attackSpeedPercent, 0, 0);
    g_cfgDamageMultiplier = (int)InterlockedCompareExchange(
        &g_damageMultiplier, 0, 0);
    g_cfgHpMultiplier = (int)InterlockedCompareExchange(
        &g_hpMultiplier, 0, 0);
    g_cfgGlobalAttack = (int)InterlockedCompareExchange(
        &g_globalAttackEnabled, 0, 0);
    g_cfgFullMapDamage = (int)InterlockedCompareExchange(
        &g_fullMapDamageEnabled, 0, 0);
    g_cfgSkillFull = (int)InterlockedCompareExchange(
        &g_skillFullEnabled, 0, 0);
    g_cfgInstantDeploy = (int)InterlockedCompareExchange(
        &g_instantDeployEnabled, 0, 0);
    g_cfgSkipWaveDelay = (int)InterlockedCompareExchange(
        &g_skipWaveDelayEnabled, 0, 0);
    g_cfgMaxDeployCost = (int)InterlockedCompareExchange(
        &g_maxDeployCostEnabled, 0, 0);
    g_cfgObjectiveLife = (int)InterlockedCompareExchange(
        &g_objectiveLifeEnabled, 0, 0);
}

// 只调一次：il2cpp 引导完成、域已挂接（Worker 线程）
void Mod_OnReady()
{
    Log("[user] Mod_OnReady —— 反射已可用，在这里找类 / 拿单例 / 装你自己的钩子");

    // ---- 示例：确认游戏主程序集找得到 ----
    Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
    Log("[user] 主程序集镜像 %s = %p", MOD_MAIN_IMAGE, (void *)img);

    Il2CppApi &api = ir::Api();
    Il2CppClass *deckClass = ir::ClassFromNS(img, "Torappu.Battle", "Deck");
    g_deckCardClass = FindNestedClass(deckClass, "Card");
    g_characterCardClass = FindNestedClass(deckClass, "CharacterCard");
    g_cardRespawnTimerField = FindFieldInHierarchy(g_deckCardClass, "m_respawnTimer");
    Il2CppClass *periodicTimerClass = ir::ClassFromNS(img, "Torappu", "PeriodicTimer");
    g_timerRemainingTimeField = FindFieldInHierarchy(
        periodicTimerClass, "m_remainingTime");

    MethodInfo *cardOnTickMethod =
        g_deckCardClass && api.il2cpp_class_get_method_from_name
        ? api.il2cpp_class_get_method_from_name(
            g_deckCardClass, "OnTick", 1)
        : nullptr;
    void *cardOnTickPointer = cardOnTickMethod
        ? ((MethodInfoHeader *)cardOnTickMethod)->methodPointer
        : nullptr;
    bool deployCooldownReady = g_characterCardClass &&
        g_cardRespawnTimerField && g_timerRemainingTimeField &&
        api.il2cpp_object_get_class && api.il2cpp_field_get_value &&
        api.il2cpp_field_set_value;
    void *cardOnTickOriginal = cardOnTickPointer && deployCooldownReady
        ? ih::Detour(cardOnTickPointer, (void *)HookCardOnTick)
        : nullptr;
    if (cardOnTickOriginal)
    {
        InterlockedExchangePointer(
            &g_originalCardOnTick, cardOnTickOriginal);
        InterlockedExchange(&g_deployCooldownHookInstalled, 1);
        Log("[deploy-cooldown] 已挂钩 Deck.Card.OnTick，仅将干员卡再部署计时器清零");
    }
    else
    {
        Log("[deploy-cooldown] 初始化失败，干员卡计时器或冷却接口不可用");
    }

    Il2CppClass *schedulerClass = ir::ClassFromNS(
        img, "Torappu.Battle", "Scheduler");
    Il2CppClass *defaultWaveHandlerClass = FindNestedClass(
        schedulerClass, "DefaultWaveHandler");
    MethodInfo *waitForPostDelayMethod = defaultWaveHandlerClass &&
        api.il2cpp_class_get_method_from_name
        ? api.il2cpp_class_get_method_from_name(
            defaultWaveHandlerClass, "WaitForPostDelay", 1)
        : nullptr;
    void *waitForPostDelayPointer = waitForPostDelayMethod
        ? ((MethodInfoHeader *)waitForPostDelayMethod)->methodPointer
        : nullptr;
    void *waitForPostDelayOriginal = waitForPostDelayPointer
        ? ih::Detour(waitForPostDelayPointer, (void *)HookWaitForPostDelay)
        : nullptr;
    if (waitForPostDelayOriginal)
    {
        InterlockedExchangePointer(
            &g_originalWaitForPostDelay, waitForPostDelayOriginal);
        InterlockedExchange(&g_waveDelayHookInstalled, 1);
        Log("[wave-delay] 已挂钩 Scheduler.DefaultWaveHandler.WaitForPostDelay");
    }
    else
    {
        Log("[wave-delay] 初始化失败，无法找到波次结束等待接口");
    }

    Il2CppClass *levelDataClass = ir::ClassFromNS(
        img, "Torappu", "LevelData");
    Il2CppClass *waveFragmentClass = FindNestedClass(
        levelDataClass, "WaveData");
    g_fragmentDataClass = FindNestedClass(waveFragmentClass, "FragmentData");
    g_actionDataClass = FindNestedClass(g_fragmentDataClass, "ActionData");
    g_waveDataClass = waveFragmentClass;
    Il2CppClass *branchDataClass = FindNestedClass(
        levelDataClass, "BranchData");
    g_branchPhaseDataClass = FindNestedClass(branchDataClass, "PhaseData");

    if (api.il2cpp_class_get_method_from_name)
    {
        g_actionDataDuplicateMethod = g_actionDataClass
            ? api.il2cpp_class_get_method_from_name(
                  g_actionDataClass, "Duplicate", 0)
            : nullptr;
        g_fragmentDataDuplicateMethod = g_fragmentDataClass
            ? api.il2cpp_class_get_method_from_name(
                  g_fragmentDataClass, "Duplicate", 0)
            : nullptr;
        g_waveDataDuplicateMethod = g_waveDataClass
            ? api.il2cpp_class_get_method_from_name(
                  g_waveDataClass, "Duplicate", 0)
            : nullptr;
        g_branchPhaseDataDuplicateMethod = g_branchPhaseDataClass
            ? api.il2cpp_class_get_method_from_name(
                  g_branchPhaseDataClass, "Duplicate", 0)
            : nullptr;
    }

    g_actionTypeField = FindFieldInHierarchy(
        g_actionDataClass, "actionType");
    g_actionPreDelayField = FindFieldInHierarchy(
        g_actionDataClass, "preDelay");
    g_actionIntervalField = FindFieldInHierarchy(
        g_actionDataClass, "interval");
    g_fragmentPreDelayField = FindFieldInHierarchy(
        g_fragmentDataClass, "preDelay");
    g_fragmentActionsField = FindFieldInHierarchy(
        g_fragmentDataClass, "actions");
    g_wavePreDelayField = FindFieldInHierarchy(g_waveDataClass, "preDelay");
    g_wavePostDelayField = FindFieldInHierarchy(g_waveDataClass, "postDelay");
    g_waveFragmentsField = FindFieldInHierarchy(g_waveDataClass, "fragments");
    g_branchPhasePreDelayField = FindFieldInHierarchy(
        g_branchPhaseDataClass, "preDelay");
    g_branchPhaseActionsField = FindFieldInHierarchy(
        g_branchPhaseDataClass, "actions");

    const bool spawnTimingDataReady =
        g_actionDataDuplicateMethod && g_fragmentDataDuplicateMethod &&
        g_waveDataDuplicateMethod && g_branchPhaseDataDuplicateMethod &&
        g_actionTypeField && g_actionPreDelayField && g_actionIntervalField &&
        g_fragmentPreDelayField && g_fragmentActionsField &&
        g_wavePreDelayField && g_wavePostDelayField && g_waveFragmentsField &&
        g_branchPhasePreDelayField && g_branchPhaseActionsField &&
        api.il2cpp_runtime_invoke && api.il2cpp_object_get_class &&
        api.il2cpp_field_get_value && api.il2cpp_field_set_value &&
        api.il2cpp_field_set_value_object && api.il2cpp_array_length;

    MethodInfo *dealWaveMethod = spawnTimingDataReady &&
        api.il2cpp_class_get_method_from_name
        ? api.il2cpp_class_get_method_from_name(
              schedulerClass, "_DealWave", 2)
        : nullptr;
    MethodInfo *dealFragmentMethod = spawnTimingDataReady &&
        api.il2cpp_class_get_method_from_name
        ? api.il2cpp_class_get_method_from_name(
              schedulerClass, "_DealFragment", 1)
        : nullptr;
    MethodInfo *dealBranchPhaseMethod = spawnTimingDataReady &&
        api.il2cpp_class_get_method_from_name
        ? api.il2cpp_class_get_method_from_name(
              schedulerClass, "_DealBranchPhase", 9)
        : nullptr;
    void *dealWavePointer = dealWaveMethod
        ? ((MethodInfoHeader *)dealWaveMethod)->methodPointer
        : nullptr;
    void *dealFragmentPointer = dealFragmentMethod
        ? ((MethodInfoHeader *)dealFragmentMethod)->methodPointer
        : nullptr;
    void *dealBranchPhasePointer = dealBranchPhaseMethod
        ? ((MethodInfoHeader *)dealBranchPhaseMethod)->methodPointer
        : nullptr;

    void *dealWaveOriginal = dealWavePointer
        ? ih::Detour(dealWavePointer, (void *)HookDealWave)
        : nullptr;
    if (dealWaveOriginal)
    {
        InterlockedExchangePointer(&g_originalDealWave, dealWaveOriginal);
        Log("[wave-delay] 已挂钩 Scheduler._DealWave");
    }
    else
    {
        Log("[wave-delay] 初始化失败，无法挂钩 Scheduler._DealWave");
    }

    void *dealFragmentOriginal = dealFragmentPointer
        ? ih::Detour(dealFragmentPointer, (void *)HookDealFragment)
        : nullptr;
    if (dealFragmentOriginal)
    {
        InterlockedExchangePointer(
            &g_originalDealFragment, dealFragmentOriginal);
        Log("[wave-delay] 已挂钩 Scheduler._DealFragment");
    }
    else
    {
        Log("[wave-delay] 初始化失败，无法挂钩 Scheduler._DealFragment");
    }

    void *dealBranchPhaseOriginal = dealBranchPhasePointer
        ? ih::Detour(dealBranchPhasePointer, (void *)HookDealBranchPhase)
        : nullptr;
    if (dealBranchPhaseOriginal)
    {
        InterlockedExchangePointer(
            &g_originalDealBranchPhase, dealBranchPhaseOriginal);
        Log("[wave-delay] 已挂钩 Scheduler._DealBranchPhase");
    }
    else
    {
        Log("[wave-delay] 初始化失败，无法挂钩 Scheduler._DealBranchPhase");
    }

    if (dealWaveOriginal && dealFragmentOriginal && dealBranchPhaseOriginal)
    {
        InterlockedExchange(&g_spawnTimingHooksInstalled, 1);
    }
    else if (!spawnTimingDataReady)
    {
        Log("[wave-delay] 出怪时间数据或复制接口不可用");
    }

    g_characterClass = ir::ClassFromNS(img, "Torappu.Battle", "Character");
    g_enemyClass = ir::ClassFromNS(img, "Torappu.Battle", "Enemy");
    g_entityClass = ir::ClassFromNS(img, "Torappu.Battle", "Entity");
    g_modifierClass = ir::ClassFromNS(img, "Torappu.Battle", "Modifier");
    g_entityMaxSpField = FindFieldInHierarchy(
        g_entityClass, "<maxSp>k__BackingField");
    g_spControllerClass = FindNestedClass(g_entityClass, "SpController");
    g_spControllerOwnerField = FindFieldInHierarchy(
        g_spControllerClass, "m_owner");

    void *getSpOriginal = g_entityClass
        ? ih::HookMethod(
              "Torappu.Battle.Entity", "get_sp", 0, (void *)HookGetSp)
        : nullptr;
    void *getSpRatioOriginal = g_entityClass
        ? ih::HookMethod(
              "Torappu.Battle.Entity", "get_spRatio", 0,
              (void *)HookGetSpRatio)
        : nullptr;
    void *setSpOriginal = g_entityClass
        ? ih::HookMethod(
              "Torappu.Battle.Entity", "SetSpInternal", 2,
              (void *)HookSetSpInternal)
        : nullptr;
    void *spControllerFullOriginal = HookClassMethod(
        g_spControllerClass, "get_isFull", 0,
        (void *)HookSpControllerIsFull);
    if (getSpOriginal)
        InterlockedExchangePointer(&g_originalGetSp, getSpOriginal);
    if (getSpRatioOriginal)
        InterlockedExchangePointer(&g_originalGetSpRatio, getSpRatioOriginal);
    if (setSpOriginal)
        InterlockedExchangePointer(&g_originalSetSpInternal, setSpOriginal);
    if (spControllerFullOriginal)
        InterlockedExchangePointer(
            &g_originalSpControllerIsFull, spControllerFullOriginal);

    const bool skillFullReady =
        getSpOriginal && getSpRatioOriginal && setSpOriginal &&
        spControllerFullOriginal && g_entityMaxSpField &&
        g_spControllerOwnerField && api.il2cpp_field_get_value;
    InterlockedExchange(&g_skillFullHookInstalled, skillFullReady ? 1 : 0);
    if (skillFullReady)
        Log("[skill-full] 已挂钩 Entity 技力读取、写入和 SpController.isFull");
    else
        Log("[skill-full] 初始化失败，技能满技力接口未完整就绪");

    g_battleCostManagerClass = ir::ClassFromNS(
        img, "Torappu.Battle", "BattleCostManager");
    g_battleControllerClass = ir::ClassFromNS(
        img, "Torappu.Battle", "BattleController");
    if (g_battleControllerClass && api.il2cpp_class_get_method_from_name)
    {
        g_battleControllerPlayerSideField = FindFieldInHierarchy(
            g_battleControllerClass, "<playerSide>k__BackingField");
    }

    const bool objectiveLifeReady =
        g_battleControllerPlayerSideField &&
        api.il2cpp_field_get_value;
    void *getLifePointOriginal = objectiveLifeReady
        ? ih::HookMethod(
              "Torappu.Battle.BattleController", "GetLifePoint", 1,
              (void *)HookGetLifePoint)
        : nullptr;
    void *getMaxLifePointOriginal = objectiveLifeReady
        ? ih::HookMethod(
              "Torappu.Battle.BattleController", "get_maxLifePoint", 0,
              (void *)HookGetMaxLifePoint)
        : nullptr;
    void *setLifePointOriginal = objectiveLifeReady
        ? ih::HookMethod(
              "Torappu.Battle.BattleController", "SetLifePoint", 3,
              (void *)HookSetLifePoint)
        : nullptr;
    if (getLifePointOriginal)
        InterlockedExchangePointer(
            &g_originalGetLifePoint, getLifePointOriginal);
    if (getMaxLifePointOriginal)
        InterlockedExchangePointer(
            &g_originalGetMaxLifePoint, getMaxLifePointOriginal);
    if (setLifePointOriginal)
        InterlockedExchangePointer(
            &g_originalSetLifePoint, setLifePointOriginal);

    const bool objectiveLifeHooksReady = getLifePointOriginal &&
        getMaxLifePointOriginal && setLifePointOriginal;
    InterlockedExchange(
        &g_objectiveLifeHooksInstalled, objectiveLifeHooksReady ? 1 : 0);
    if (objectiveLifeHooksReady)
        Log("[objective-life] 已挂钩 BattleController 目标生命值接口");
    else
        Log("[objective-life] 初始化失败，关卡目标生命值接口未就绪");

    if (g_battleCostManagerClass && g_battleControllerClass &&
        api.il2cpp_class_get_method_from_name)
    {
        g_costManagerControllerField = FindFieldInHierarchy(
            g_battleCostManagerClass, "m_controller");
        g_battleControllerPlayerSideGetter =
            api.il2cpp_class_get_method_from_name(
                g_battleControllerClass, "get_playerSide", 0);
        g_costManagerGetMaxCost = api.il2cpp_class_get_method_from_name(
            g_battleCostManagerClass, "GetMaxCost", 1);
    }

    const bool maxDeployCostReady =
        g_costManagerControllerField &&
        g_battleControllerPlayerSideGetter && g_costManagerGetMaxCost &&
        api.il2cpp_field_get_value && api.il2cpp_runtime_invoke &&
        api.il2cpp_object_unbox;
    void *setBattleCostOriginal = maxDeployCostReady
        ? ih::HookMethod(
              "Torappu.Battle.BattleCostManager", "SetCost", 2,
              (void *)HookSetBattleCost)
        : nullptr;
    if (setBattleCostOriginal)
    {
        InterlockedExchangePointer(
            &g_originalSetBattleCost, setBattleCostOriginal);
        InterlockedExchange(&g_maxDeployCostHookInstalled, 1);
        Log("[deploy-cost] 已挂钩 BattleCostManager.SetCost，仅锁定当前玩家费用上限");
    }
    else
    {
        Log("[deploy-cost] 初始化失败，费用管理器或玩家阵营接口不可用");
    }

    g_basicAttackClass = ir::ClassFromNS(
        img, "Torappu.Battle.Abilities", "AbstractBasicAttack");
    g_rangeSelectorClass = ir::ClassFromNS(
        img, "Torappu.Battle", "RangeSelector");
    g_targetSelectorClass = ir::ClassFromNS(
        img, "Torappu.Battle", "TargetSelector");
    g_globalRangeClass = ir::ClassFromNS(
        img, "Torappu.Battle", "GlobalRange");
    if (g_rangeSelectorClass && ir::Api().il2cpp_class_get_field_from_name)
        g_selectorRangeField = ir::Api().il2cpp_class_get_field_from_name(
            g_rangeSelectorClass, "m_range");

    if (g_enemyClass && g_entityClass && g_modifierClass &&
        ir::Api().il2cpp_class_get_method_from_name)
    {
        g_enemyIsAliveMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_entityClass, "get_isAlive", 0);
        g_enemyIsLocatedMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_entityClass, "get_isLocated", 0);
        g_enemyGetMaxHpMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_entityClass, "get_maxHp", 0);
        g_modifierFactoryMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_modifierClass, "NewDamageModifierAfterCalculate", 7);
        g_entityApplyModifierMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_entityClass, "ApplyModifier", 2);
        g_entitySetHpInternalMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_entityClass, "SetHpInternal", 4);
        g_entitySetHpDirectlyMethod = ir::Api().il2cpp_class_get_method_from_name(
            g_entityClass, "SetHpDirectly", 1);
    }

    const bool fullMapDamageReady =
        g_enemyClass && g_enemyIsAliveMethod && g_enemyIsLocatedMethod &&
        g_enemyGetMaxHpMethod && g_modifierFactoryMethod &&
        g_entityApplyModifierMethod && g_entitySetHpDirectlyMethod &&
        ArkGcAvailable() &&
        ir::Api().il2cpp_runtime_invoke && ir::Api().il2cpp_object_unbox;
    InterlockedExchange(&g_fullMapDamageReady, fullMapDamageReady ? 1 : 0);
    if (fullMapDamageReady)
        Log("[full-map-damage] 全图伤害接口就绪");
    else
        Log("[full-map-damage] 初始化失败，敌人枚举或伤害接口不可用");

    if (!g_characterClass)
    {
        Log("[attack-speed] 找不到 Torappu.Battle.Character，未安装攻速钩子");
    }
    else
    {
        void *original = ih::HookMethod(
            "Torappu.Battle.Entity", "get_attackTime", 0, (void *)HookGetAttackTime);
        if (original)
        {
            InterlockedExchangePointer(&g_originalGetAttackTime, original);
            InterlockedExchange(&g_attackTimeHookInstalled, 1);
            Log("[attack-speed] 已挂钩 Entity.get_attackTime，仅影响 Character 子类");
        }
        else
        {
            Log("[attack-speed] Entity.get_attackTime 挂钩失败");
        }

        void *getMaxHpOriginal = ih::HookMethod(
            "Torappu.Battle.Entity", "get_maxHp", 0, (void *)HookGetMaxHp);
        void *getInitHpOriginal = ih::HookMethod(
            "Torappu.Battle.Entity", "get_initHp", 0, (void *)HookGetInitHp);
        if (getMaxHpOriginal)
        {
            InterlockedExchangePointer(&g_originalGetMaxHp, getMaxHpOriginal);
            Log("[hp] Entity.get_maxHp 钩子已安装");
        }
        else
        {
            Log("[hp] Entity.get_maxHp 钩子安装失败");
        }
        if (getInitHpOriginal)
        {
            InterlockedExchangePointer(&g_originalGetInitHp, getInitHpOriginal);
            Log("[hp] Entity.get_initHp 钩子已安装");
        }
        else
        {
            Log("[hp] Entity.get_initHp 钩子安装失败");
        }
        if (getMaxHpOriginal && getInitHpOriginal)
        {
            InterlockedExchange(&g_hpHooksInstalled, 1);
            Log("[hp] 生命倍率钩子就绪，仅影响 Character 子类");
        }

        void *damageOriginal = ih::HookMethod(
            "Torappu.Battle.BattleFormula", "CalculateDamageNoEvent", 3,
            (void *)HookCalculateDamageNoEvent);
        if (damageOriginal)
        {
            InterlockedExchangePointer(&g_originalCalculateDamageNoEvent, damageOriginal);
            InterlockedExchange(&g_damageHookInstalled, 1);
            Log("[damage] 已挂钩 BattleFormula.CalculateDamageNoEvent，仅增强 Character 子类造成的伤害");
        }
        else
        {
            Log("[damage] BattleFormula.CalculateDamageNoEvent 挂钩失败");
        }

        void *unitRangeOriginal = ih::HookMethod(
            "Torappu.Battle.Unit", "IsInHitRange", 1, (void *)HookIsInHitRange);
        if (unitRangeOriginal)
        {
            InterlockedExchangePointer(&g_originalIsInHitRange, unitRangeOriginal);
            InterlockedExchange(&g_unitHitRangeHookInstalled, 1);
            Log("[global-attack] 已挂钩 Unit.IsInHitRange，仅影响 Character 子类");
        }
        else
        {
            Log("[global-attack] Unit.IsInHitRange 挂钩失败");
        }

        void *selectorRangeOriginal = ih::HookMethod(
            "Torappu.Battle.RangeSelector", "CheckTargetInOriginRange", 1,
            (void *)HookCheckTargetInOriginRange);
        if (selectorRangeOriginal)
        {
            InterlockedExchangePointer(
                &g_originalCheckTargetInOriginRange, selectorRangeOriginal);
            InterlockedExchange(&g_attackSelectorRangeHookInstalled, 1);
            Log("[global-attack] 已挂钩 RangeSelector.CheckTargetInOriginRange，仅影响干员普通攻击选择器");
        }
        else
        {
            Log("[global-attack] RangeSelector.CheckTargetInOriginRange 挂钩失败");
        }

        void *selectorCheckOriginal = ih::HookMethod(
            "Torappu.Battle.RangeSelector", "CheckTargetIn", 1,
            (void *)HookRangeSelectorCheckTargetIn);
        if (selectorCheckOriginal)
        {
            InterlockedExchangePointer(
                &g_originalRangeSelectorCheckTargetIn, selectorCheckOriginal);
            InterlockedExchange(&g_attackSelectorCheckHookInstalled, 1);
            Log("[global-attack] 已挂钩 RangeSelector.CheckTargetIn，仅影响干员普通攻击选择器");
        }
        else
        {
            Log("[global-attack] RangeSelector.CheckTargetIn 挂钩失败");
        }

        MethodInfo *targetSearchMethod =
            FindTargetSearchMethod(g_targetSelectorClass, "Vector2");
        MethodInfo *targetSearchLocatableMethod =
            FindTargetSearchMethod(g_targetSelectorClass, "ILocatable");
        void *selectorSearchOriginal = targetSearchMethod
            ? ih::Detour(
                  ((MethodInfoHeader *)targetSearchMethod)->methodPointer,
                  (void *)HookRangeSelectorFindTargets)
            : nullptr;
        void *selectorSearchLocatableOriginal = targetSearchLocatableMethod
            ? ih::Detour(
                  ((MethodInfoHeader *)targetSearchLocatableMethod)->methodPointer,
                  (void *)HookRangeSelectorFindTargetsAtLocatable)
            : nullptr;
        if (selectorSearchOriginal)
            InterlockedExchangePointer(
                &g_originalFindTargetsInRange, selectorSearchOriginal);
        if (selectorSearchLocatableOriginal)
            InterlockedExchangePointer(
                &g_originalFindTargetsAtLocatable, selectorSearchLocatableOriginal);

        if (selectorSearchOriginal && selectorSearchLocatableOriginal)
        {
            InterlockedExchange(&g_attackSelectorSearchHookInstalled, 1);
            Log("[global-attack] 已挂钩 TargetSelector.FindTargets_DISPOSE 的两个入口");
        }
        else
        {
            Log("[global-attack] TargetSelector.FindTargets_DISPOSE 入口挂钩失败");
        }

        void *selectorTilesOriginal = ih::HookMethod(
            "Torappu.Battle.RangeSelector", "FindTiles", 1,
            (void *)HookRangeSelectorFindTiles);
        if (selectorTilesOriginal)
        {
            InterlockedExchangePointer(
                &g_originalFindTilesInRange, selectorTilesOriginal);
            InterlockedExchange(&g_attackSelectorTilesHookInstalled, 1);
            Log("[global-attack] 已挂钩 RangeSelector.FindTiles");
        }
        else
        {
            Log("[global-attack] RangeSelector.FindTiles 挂钩失败");
        }

        void *selectorGetRangeOriginal = ih::HookMethod(
            "Torappu.Battle.RangeSelector", "get_range", 0,
            (void *)HookRangeSelectorGetRange);
        if (selectorGetRangeOriginal)
        {
            InterlockedExchangePointer(
                &g_originalGetRange, selectorGetRangeOriginal);
            InterlockedExchange(&g_attackSelectorGetRangeHookInstalled, 1);
            Log("[global-attack] 已挂钩 RangeSelector.get_range");
        }
        else
        {
            Log("[global-attack] RangeSelector.get_range 挂钩失败");
        }
    }

    if (!g_basicAttackClass)
        Log("[global-attack] 找不到 Torappu.Battle.Abilities.AbstractBasicAttack，普通攻击范围钩子不可用");
    if (!g_rangeSelectorClass || !g_selectorRangeField || !g_globalRangeClass)
        Log("[global-attack] RangeSelector.m_range 或 GlobalRange 类型不可用，范围替换无法工作");

    // ---- 示例：拿一个泛型单例的实例 ----
    // 很多 Unity 游戏用 SingletonMonoBehaviour<T>，实例存在基类的静态字段 s_instance 上，
    // 且静态字段的槽位在**膨胀后的实例化类**里 —— 所以要沿父类链找。
    //
    //   Il2CppClass *klass = ir::FindClass("Game.Battle", "BattleManager");
    //   if (klass) {
    //       Il2CppClass *owner = nullptr;
    //       FieldInfo *sf = FindStaticFieldInParents(klass, "s_instance", &owner);
    //       if (sf && ir::Api().il2cpp_field_static_get_value) {
    //           void *inst = nullptr;
    //           ir::Api().il2cpp_field_static_get_value(sf, &inst);
    //           Log("[user] 单例实例 = %p", inst);
    //           // ★ 把 inst 存到全局，Mod_OnTick 里周期性读它的字段
    //       }
    //   }
    //
    // 想 dump 一个类看字段偏移：在 mod.ini 里写 dump_class = 命名空间.类名
    // 不用改代码，下次注入就会自动打印（见 probe.cpp 的 ReflectDumpClass）。
}

// Worker 线程，每秒一次（已 attach 域）
void Mod_OnTick()
{
    if (InterlockedCompareExchange(&g_fullMapDamageEnabled, 0, 0) &&
        InterlockedCompareExchange(&g_fullMapDamageTaskPending, 1, 0) == 0 &&
        !ArkTaskPostMain(ApplyFullMapDamage, nullptr, "full-map-damage"))
        InterlockedExchange(&g_fullMapDamageTaskPending, 0);

    // ---- 示例：每秒读一次单例里的字段，只在值变化时打日志（★ 必须限流）----
    //
    //   static int s_lastHp = -1;
    //   void *inst = g_mySingleton;              // Mod_OnReady 里缓存的
    //   if (inst && g_fHp) {
    //       int hp = 0;
    //       if (ir::Api().il2cpp_field_get_value)
    //           ir::Api().il2cpp_field_get_value((Il2CppObject *)inst, g_fHp, &hp);
    //       if (hp != s_lastHp) { Log("[user] hp %d -> %d", s_lastHp, hp); s_lastHp = hp; }
    //   }
    //
    // ★ 只在变化时打日志。每帧/每秒无脑 Log() 会把日志文件刷到几百 MB，
    //   而且写文件是临界区，会拖慢游戏逻辑线程。
    //
    // ★ 跨场景/重开一局后别再用缓存的 Unity 对象指针 —— 判存活看
    //   m_CachedPtr(+0x10) != nullptr，别用 activeSelf / name 判断。
}

// 游戏渲染线程，每帧（面板关着也跑）
void Mod_OnFrame()
{
    // ★ 这里不能调 il2cpp（不在游戏逻辑线程上）。只做轻量状态推进。
    // 想画全屏叠加（准星、世界坐标标注）用：
    //   UiSetOverlayDrawHook(MyOverlayDraw);   // 在 Mod_OnReady 里注册一次
}

// 游戏逻辑线程（class_from_name 钩子里），il2cpp 已 attach
void Mod_OnGameThread()
{
    // ★ 这个函数每次游戏做类型查找都会命中 —— 高频！
    // 只做「消费请求」这种 O(1) 的事，别在这里跑循环、别在这里 Log 无意义的东西。
    ConsumeRequest();
}

// 渲染线程，在面板 TabBar 里追加你自己的 tab
void Mod_DrawPanelTabs()
{
    if (ImGui::BeginTabItem("波次间隔"))
    {
        LONG postDelayInstalled = InterlockedCompareExchange(
            &g_waveDelayHookInstalled, 0, 0);
        LONG spawnTimingInstalled = InterlockedCompareExchange(
            &g_spawnTimingHooksInstalled, 0, 0);
        LONG installed = postDelayInstalled && spawnTimingInstalled;
        bool enabled = InterlockedCompareExchange(
            &g_skipWaveDelayEnabled, 0, 0) != 0;

        ImGui::TextDisabled("跳过波次等待和预设出怪间隔，按游戏逻辑尽快处理全部出场事件");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::Checkbox("消除波次及出怪等待", &enabled))
        {
            InterlockedExchange(&g_skipWaveDelayEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "波次或出怪间隔接口未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("部署冷却"))
    {
        LONG installed = InterlockedCompareExchange(
            &g_deployCooldownHookInstalled, 0, 0);
        bool enabled = InterlockedCompareExchange(
            &g_instantDeployEnabled, 0, 0) != 0;

        ImGui::TextDisabled("启用后将干员卡的再部署计时器立即清零");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::Checkbox("干员部署冷却归零", &enabled))
        {
            InterlockedExchange(&g_instantDeployEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "部署冷却接口未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("部署费用"))
    {
        LONG installed = InterlockedCompareExchange(
            &g_maxDeployCostHookInstalled, 0, 0);
        bool enabled = InterlockedCompareExchange(
            &g_maxDeployCostEnabled, 0, 0) != 0;

        ImGui::TextDisabled("启用后，玩家部署费用会立即恢复到本关费用上限");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::Checkbox("部署费用保持最大", &enabled))
        {
            InterlockedExchange(&g_maxDeployCostEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "部署费用接口未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("目标生命"))
    {
        LONG installed = InterlockedCompareExchange(
            &g_objectiveLifeHooksInstalled, 0, 0);
        bool enabled = InterlockedCompareExchange(
            &g_objectiveLifeEnabled, 0, 0) != 0;

        ImGui::TextDisabled("开启后将当前玩家阵营的关卡目标生命值保持为 999");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::Checkbox("目标生命值设为 999", &enabled))
        {
            InterlockedExchange(&g_objectiveLifeEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "目标生命值接口未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("全图伤害"))
    {
        bool enabled =
            InterlockedCompareExchange(&g_fullMapDamageEnabled, 0, 0) != 0;
        ImGui::TextDisabled("每秒对场上存活敌人造成相当于其最大生命值的真实伤害");
        LONG ready = InterlockedCompareExchange(&g_fullMapDamageReady, 0, 0);
        ImGui::BeginDisabled(ready == 0);
        if (ImGui::Checkbox("启用全图伤害", &enabled))
        {
            InterlockedExchange(&g_fullMapDamageEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();
        ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        LONG enumerated = InterlockedCompareExchange(
            &g_fullMapDamageLastEnumerated, 0, 0);
        LONG killed = InterlockedCompareExchange(&g_fullMapDamageLastKilled, 0, 0);
        LONG applied = InterlockedCompareExchange(
            &g_fullMapDamageLastModifiersApplied, 0, 0);
        ImGui::Text("上次扫描 %ld 个，伤害生效 %ld 个，击杀 %ld 个",
                    (long)enumerated, (long)applied, (long)killed);
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("攻速倍率"))
    {
        LONG installed = InterlockedCompareExchange(&g_attackTimeHookInstalled, 0, 0);
        LONG percent = InterlockedCompareExchange(&g_attackSpeedPercent, 0, 0);
        float multiplier = percent / 100.0f;

        ImGui::TextDisabled("仅影响干员，不影响敌方单位");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::SliderFloat("倍率", &multiplier, 0.25f, 20.0f, "x%.2f"))
        {
            LONG newPercent = (LONG)(multiplier * 100.0f + 0.5f);
            InterlockedExchange(&g_attackSpeedPercent, newPercent);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前倍率：x%.2f", multiplier);
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "攻速钩子未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("技能技力"))
    {
        LONG installed = InterlockedCompareExchange(
            &g_skillFullHookInstalled, 0, 0);
        bool enabled = InterlockedCompareExchange(
            &g_skillFullEnabled, 0, 0) != 0;

        ImGui::TextDisabled("开启后所有干员的技能会保持满技力，随时可以释放");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::Checkbox("干员技能保持满技力", &enabled))
        {
            InterlockedExchange(&g_skillFullEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f),
                               "技能技力接口未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("伤害倍率"))
    {
        LONG installed = InterlockedCompareExchange(&g_damageHookInstalled, 0, 0);
        int multiplier = (int)InterlockedCompareExchange(&g_damageMultiplier, 0, 0);

        ImGui::TextDisabled("仅增强干员造成的伤害，不影响敌方单位");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::SliderInt("倍率", &multiplier, 1, 100000, "x%d"))
        {
            InterlockedExchange(&g_damageMultiplier, (LONG)multiplier);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前倍率：x%ld", (long)multiplier);
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "伤害钩子未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("生命倍率"))
    {
        LONG installed = InterlockedCompareExchange(&g_hpHooksInstalled, 0, 0);
        int multiplier = (int)InterlockedCompareExchange(&g_hpMultiplier, 0, 0);

        ImGui::TextDisabled("仅影响干员生命值，不影响敌方单位");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::SliderInt("倍率", &multiplier, 1, 100, "x%d"))
        {
            InterlockedExchange(&g_hpMultiplier, (LONG)multiplier);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前倍率：x%ld", (long)multiplier);
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "生命倍率钩子未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (ImGui::BeginTabItem("全图攻击"))
    {
        LONG unitRangeInstalled = InterlockedCompareExchange(
            &g_unitHitRangeHookInstalled, 0, 0);
        LONG selectorRangeInstalled = InterlockedCompareExchange(
            &g_attackSelectorRangeHookInstalled, 0, 0);
        LONG selectorCheckInstalled = InterlockedCompareExchange(
            &g_attackSelectorCheckHookInstalled, 0, 0);
        LONG selectorSearchInstalled = InterlockedCompareExchange(
            &g_attackSelectorSearchHookInstalled, 0, 0);
        LONG installed = unitRangeInstalled && selectorRangeInstalled &&
            selectorCheckInstalled && selectorSearchInstalled &&
            g_basicAttackClass && g_globalRangeClass && g_selectorRangeField;
        bool enabled = InterlockedCompareExchange(&g_globalAttackEnabled, 0, 0) != 0;

        ImGui::TextDisabled("开启后干员攻击范围与选敌范围覆盖全图");
        ImGui::BeginDisabled(installed == 0);
        if (ImGui::Checkbox("启用全图攻击", &enabled))
        {
            InterlockedExchange(&g_globalAttackEnabled, enabled ? 1 : 0);
            ArkCfgMarkDirty();
        }
        ImGui::EndDisabled();

        if (installed)
            ImGui::Text("当前状态：%s", enabled ? "已启用" : "已关闭");
        else
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.25f, 1.0f), "全图攻击钩子未就绪，查看日志");
        ImGui::EndTabItem();
    }

    if (!ImGui::BeginTabItem("我的功能"))
        return;

    // ---- 示例：两个按钮 + 结果回显，完整演示「请求队列」模式 ----
    ImGui::TextDisabled("按钮跑在渲染线程，真正执行在游戏逻辑线程（见 user_hooks.cpp）");
    ImGui::Separator();

    static char clsBuf[128] = { 0 };
    ImGui::SetNextItemWidth(320.0f);
    ImGui::InputTextWithHint("##cls", "要 dump 的类（命名空间.类名）", clsBuf, sizeof(clsBuf));

    if (ImGui::Button("① 在游戏逻辑线程打日志", ImVec2(260.0f, 0.0f)))
        PostRequest(REQ_LOG_HELLO, "");
    ImGui::SameLine();
    ImGui::BeginDisabled(!clsBuf[0]);
    if (ImGui::Button("② dump 这个类", ImVec2(180.0f, 0.0f)))
        PostRequest(REQ_DUMP_CLASS, clsBuf);
    ImGui::EndDisabled();

    ImGui::Separator();
    ImGui::Text("已提交 %ld 条，已完成 %ld 条", (long)g_reqSeq, (long)g_reqDone);
    if (g_hasResult)
        ImGui::TextWrapped("上次结果：%s", g_lastResult);

    ImGui::TextDisabled("提示：不想改代码就想 dump 一个类，在 mod.ini 里填 dump_class = ...");

    ImGui::EndTabItem();
}

// 卸载时清理（在 IL2CPP detour 还原**之前**调用）。
// 两种场景都会走到这里：注入器主动卸载/热重载，以及**游戏自己退出**（点 X）。
void Mod_OnShutdown()
{
    Log("[user] Mod_OnShutdown —— 停你起的线程、还你借的资源");
    // 例：置停止标志 + 等你自己 CreateThread 起的线程退出。
    // ★ 镜像随后会被 VirtualFreeEx（注入器卸载）/ 进程即将退出（游戏自己退出），
    //   跑在镜像里的线程必须在此之前退出，否则线程执行已释放的代码 -> 崩。
    // ★ 本函数可能被**游戏退出清理线程**调用（不是注入器线程），
    //   别在这里等游戏消息线程或渲染线程，否则会把退出流程拖住。
}
