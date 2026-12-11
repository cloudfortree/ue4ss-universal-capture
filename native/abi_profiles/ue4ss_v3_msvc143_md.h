#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

// Exact forward-declared UE4SS tag types so MSVC std::function::_Func_base::_Do_call
// matches UE4SS.dll's exact reference-collapsing ABI (`TCallbackIterationData<void>&`,
// `UEngine*&&`, `float&&`, `bool&&`) AND RTTI target signature bit-for-bit!
namespace RC::Unreal {
class UEngine;
class UGameViewportClient;
class UObject;
class UFunction;
class UnrealScriptFunctionCallableContext {
public:
    void*   context  = nullptr; // +0x00 UObject*
    void*   theStack = nullptr; // +0x08 FFrame*
    void*   result   = nullptr; // +0x10 void*
    int32_t hookId   = 0;       // +0x18 int32_t
};
namespace Hook {
template <typename ReturnType>
struct TCallbackIterationData;
} // namespace Hook
} // namespace RC::Unreal

namespace uecap::abi {

// Verified ABI profile for stock Release MSVC v143+ (/MD) RE-UE4SS v3.x & v4.x builds:
//   - Official v3.0.1 (d935b5b23bac03b65c14ae38382b02007204cc2e): 10 CppUserModBase virtual slots -> Level 1
//   - Post-v3.0.1 dev (#201ceabf), Experimental (#560411f1, #235d248e), Official v4.0.0: 16 virtual slots -> Level 2
//   - All verified hosts share:
//       sizeof(RC::CppUserModBase)                <= 0x100 (actual 0xC0), SSO _Myres == 7 at +0x38/+0x58/+0x78
//       sizeof(RC::Unreal::Hook::FCallbackOptions)== 0x48 (72 bytes, Level 2 hosts)
//       sizeof(std::function<...>)                == 0x40 (64 bytes)
//       sizeof(RC::Unreal::FString)               == 0x10 (16 bytes)
//       sizeof(RC::Unreal::FWeakObjectPtr)        == 0x08 (8 bytes: int32 index + int32 serial)
inline constexpr const char* kAbiProfileName             = "ue4ss_v3_msvc143_md";
inline constexpr bool        kAllowLevel2Reflection      = true;
inline constexpr size_t      kCppUserModBaseStorageCap   = 0x100;
inline constexpr size_t      kMinModVtableSlots          = 10;
inline constexpr size_t      kMaxModVtableSlots          = 32;
inline constexpr size_t      kSlotScalarDeletingDtor     = 0;
inline constexpr size_t      kSlotOnUpdate               = 1;
inline constexpr size_t      kSlotOnUnrealInit           = 2;
inline constexpr size_t      kFCallbackOptionsSize       = 0x48;
inline constexpr size_t      kStdFunctionSize            = 0x40;
inline constexpr size_t      kFStringSize                = 0x10;
inline constexpr size_t      kFWeakObjectPtrSize         = 0x08;
inline constexpr size_t      kFFieldClassVariantSize     = 0x10;

struct alignas(8) CppUserModBaseStorage {
    uint8_t opaque[kCppUserModBaseStorageCap]{};
};
static_assert(sizeof(CppUserModBaseStorage) == kCppUserModBaseStorageCap, "CppUserModBase storage size mismatch");

// Exact layout verified against UE4SS.pdb (#201ceabf) and Official v4.0.0 / #560411f1 disassembly:
//   +0x00: bool (2 flags -> word cleared to 0)
//   +0x08: std::wstring (32 bytes in Release /MD, SSO _Myres == 7 at +0x20)
//   +0x28: std::wstring (32 bytes in Release /MD, SSO _Myres == 7 at +0x40)
struct FCallbackOptionsAbi {
    bool         bFlag0 = false;
    bool         bFlag1 = false;
    std::wstring ownerModName;
    std::wstring hookName;
};

#if !defined(_DEBUG) && defined(_DLL)
static_assert(sizeof(std::wstring) == 32, "Expected MSVC Release /MD std::wstring size == 32");
static_assert(sizeof(FCallbackOptionsAbi) == kFCallbackOptionsSize, "FCallbackOptionsAbi size must equal 0x48");
static_assert(offsetof(FCallbackOptionsAbi, ownerModName) == 0x08, "FCallbackOptionsAbi ownerModName offset must equal 0x08");
static_assert(offsetof(FCallbackOptionsAbi, hookName) == 0x28, "FCallbackOptionsAbi hookName offset must equal 0x28");
#endif

using EngineTickFn         = std::function<void(RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UEngine*, float, bool)>;
using ViewportTickFn       = std::function<void(RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UGameViewportClient*, float)>;
using ProcessEventFn       = std::function<void(RC::Unreal::Hook::TCallbackIterationData<void>&, RC::Unreal::UObject*, RC::Unreal::UFunction*, void*)>;
using ScriptFunctionHookFn = std::function<void(RC::Unreal::UnrealScriptFunctionCallableContext&, void*)>;

static_assert(sizeof(EngineTickFn)         == kStdFunctionSize, "MSVC EngineTickFn size must equal 0x40");
static_assert(sizeof(ViewportTickFn)       == kStdFunctionSize, "MSVC ViewportTickFn size must equal 0x40");
static_assert(sizeof(ProcessEventFn)       == kStdFunctionSize, "MSVC ProcessEventFn size must equal 0x40");
static_assert(sizeof(ScriptFunctionHookFn) == kStdFunctionSize, "MSVC ScriptFunctionHookFn size must equal 0x40");
static_assert(sizeof(std::pair<int32_t, int32_t>) == 8, "Expected std::pair<int32_t, int32_t> size == 8");

struct alignas(8) FStringAbi {
    wchar_t* data     = nullptr;
    int32_t  arrayNum = 0;
    int32_t  arrayMax = 0;
};
static_assert(sizeof(FStringAbi) == kFStringSize, "FStringAbi size must equal 0x10");

struct alignas(4) FWeakObjectPtrAbi {
    int32_t objectIndex        = -1;
    int32_t objectSerialNumber = 0;
};
static_assert(sizeof(FWeakObjectPtrAbi) == kFWeakObjectPtrSize, "FWeakObjectPtrAbi size must equal 0x08");

struct alignas(8) FFieldClassVariantAbi {
    void*   container  = nullptr;
    bool    bIsUObject = false;
    uint8_t pad[7]{};
};
static_assert(sizeof(FFieldClassVariantAbi) == kFFieldClassVariantSize, "FFieldClassVariantAbi size must equal 0x10");

// Exact MSVC x64 mangled export symbols verified against stock RE-UE4SS v3.0.1-dev (#201ceabf),
// Experimental (#560411f1, #235d248e), and Official v4.0.0.
struct Ue4ssSymbolsV3 {
    // Lifecycle & Mod Base (required for Level 1 & Level 2)
    static constexpr const char* kCppUserModBaseCtor        = "??0CppUserModBase@RC@@QEAA@XZ";
    static constexpr const char* kCppUserModBaseDtor        = "??1CppUserModBase@RC@@UEAA@XZ";
    static constexpr const char* kCppUserModBaseOnUpdate    = "?on_update@CppUserModBase@RC@@UEAAXXZ";
    static constexpr const char* kCppUserModBaseOnUnrealInit= "?on_unreal_init@CppUserModBase@RC@@UEAAXXZ";
    static constexpr const char* kRegisterOnUnrealInit      = "?register_on_unreal_init@CppUserModBase@RC@@IEAAXP6AXPEAV12@@Z@Z";
    static constexpr const char* kIsUe4ssInitialized        = "is_ue4ss_initialized";
    static constexpr const char* kIsEngineTickAvailable     = "?IsEngineTickAvailable@UE4SSRuntime@RC@@SA_NXZ";

    // Host GameThread Identity Verification (required for Level 2)
    static constexpr const char* kIsInGameThreadRaw         = "?IsInGameThreadRaw@Unreal@RC@@YA_NXZ";
    static constexpr const char* kIsGameThreadInitialized   = "?IsGameThreadInitialized@Unreal@RC@@YA_NXZ";

    // Callback Options & ID-returning Hook Registration (zero RegisterLoadMap* FURL-by-value coupling!)
    static constexpr const char* kFCallbackOptionsCtor      = "??0FCallbackOptions@Hook@Unreal@RC@@QEAA@XZ";
    static constexpr const char* kFCallbackOptionsDtor      = "??1FCallbackOptions@Hook@Unreal@RC@@QEAA@XZ";
    static constexpr const char* kRegEngineTickPreId        = "?RegisterEngineTickPreCallback@Hook@Unreal@RC@@YA_KV?$function@$$A6AXAEAV?$TCallbackIterationData@X@Hook@Unreal@RC@@PEAVUEngine@34@M_N@Z@std@@UFCallbackOptions@123@@Z";
    static constexpr const char* kRegViewportTickPreId      = "?RegisterGameViewportClientTickPreCallback@Hook@Unreal@RC@@YA_KV?$function@$$A6AXAEAV?$TCallbackIterationData@X@Hook@Unreal@RC@@PEAVUGameViewportClient@34@M@Z@std@@UFCallbackOptions@123@@Z";
    static constexpr const char* kRegProcessEventPreId      = "?RegisterProcessEventPreCallback@Hook@Unreal@RC@@YA_KV?$function@$$A6AXAEAV?$TCallbackIterationData@X@Hook@Unreal@RC@@PEAVUObject@34@PEAVUFunction@34@PEAX@Z@std@@UFCallbackOptions@123@@Z";
    static constexpr const char* kUnregisterCallback        = "?UnregisterCallback@Hook@Unreal@RC@@YA_N_K@Z";

    // Version-abstracted GUObjectArray, FWeakObjectPtr & UObjectGlobals lookup
    static constexpr const char* kStaticFindObjectSlow      = "?StaticFindObject_InternalSlow@UObjectGlobals@Unreal@RC@@YAPEAVUObject@23@PEAVUClass@23@PEAV423@PEB_W_N@Z";
    static constexpr const char* kFindFirstOfW              = "?FindFirstOf@UObjectGlobals@Unreal@RC@@YAPEAVUObject@23@PEB_W@Z";
    static constexpr const char* kFindAllOfW                = "?FindAllOf@UObjectGlobals@Unreal@RC@@YAXPEB_WAEAV?$vector@PEAVUObject@Unreal@RC@@V?$allocator@PEAVUObject@Unreal@RC@@@std@@@std@@@Z";
    static constexpr const char* kObjArrayGetNumElements    = "?GetNumElements@FUObjectArray@Unreal@RC@@SAHXZ";
    static constexpr const char* kObjArrayIndexToObject     = "?IndexToObject@FUObjectArray@Unreal@RC@@SAPEAUFUObjectItem@23@H@Z";
    static constexpr const char* kObjItemGetUObject         = "?GetUObject@FUObjectItem@Unreal@RC@@QEBAPEAVUObject@23@XZ";
    static constexpr const char* kObjItemIsUnreachable      = "?IsUnreachable@FUObjectItem@Unreal@RC@@QEBA_NXZ";
    static constexpr const char* kFWeakObjPtrCtor           = "??0FWeakObjectPtr@Unreal@RC@@QEAA@PEBVUObject@12@@Z";
    static constexpr const char* kFWeakObjPtrGet            = "?Get@FWeakObjectPtr@Unreal@RC@@QEBAPEAVUObject@23@XZ";

    // UObject / UStruct / UFunction / FProperty reflection
    static constexpr const char* kUObjectProcessEvent       = "?ProcessEvent@UObject@Unreal@RC@@QEAAXPEAVUFunction@23@PEAX@Z";
    static constexpr const char* kUObjectGetWorld           = "?GetWorld@UObject@Unreal@RC@@QEBAPEAVUWorld@23@XZ";
    static constexpr const char* kUObjectIsUnreachable      = "?IsUnreachable@UObject@Unreal@RC@@QEAA_NXZ";
    static constexpr const char* kUObjectGetFullName        = "?GetFullName@UObject@Unreal@RC@@QEBA?AV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@PEAV123@@Z";
    static constexpr const char* kUObjectGetName            = "?GetName@UObject@Unreal@RC@@QEBA?AV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@XZ";
    static constexpr const char* kUObjectGetPropByName      = "?GetPropertyByNameInChain@UObject@Unreal@RC@@QEAAPEAVFProperty@23@PEB_W@Z";
    static constexpr const char* kUObjectGetFuncByName      = "?GetFunctionByNameInChain@UObject@Unreal@RC@@QEAAPEAVUFunction@23@PEB_W@Z";
    static constexpr const char* kUObjectGetValPtrByName    = "?GetValuePtrByPropertyNameInChain@UObject@Unreal@RC@@QEAAPEAXPEB_W@Z";
    static constexpr const char* kUObjectGetClassPrivate    = "?GetClassPrivate@UObjectBase@Unreal@RC@@QEAAAEAPEAVUClass@23@XZ";
    static constexpr const char* kUObjectGetOuterPrivate    = "?GetOuterPrivate@UObjectBase@Unreal@RC@@QEAAAEAPEAVUObject@23@XZ";
    static constexpr const char* kUStructGetSuperStruct     = "?GetSuperStruct@UStruct@Unreal@RC@@QEAAAEAPEAV123@XZ";
    static constexpr const char* kUStructGetFirstProperty   = "?GetFirstProperty@UStruct@Unreal@RC@@QEAAPEAVFProperty@23@XZ";
    static constexpr const char* kUFunctionGetParmsSize     = "?GetParmsSize@UFunction@Unreal@RC@@QEAAAEAGXZ";

    // FField / FProperty (NOTE: GetOffset_Internal, GetArrayDim, GetPropertyFlags, GetNext, GetInner return REFERENCES!
    //                      GetSize() ALREADY equals ElementSize * ArrayDim!)
    static constexpr const char* kFFieldGetNext             = "?GetNext@FField@Unreal@RC@@AEAAAEAPEAV123@XZ";
    static constexpr const char* kFFieldGetName             = "?GetName@FField@Unreal@RC@@QEBA?AV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@XZ";
    static constexpr const char* kFFieldGetClass            = "?GetClass@FField@Unreal@RC@@QEAA?AVFFieldClassVariant@23@XZ";
    static constexpr const char* kFFieldClassVariantGetName = "?GetName@FFieldClassVariant@Unreal@RC@@QEBA?AV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@XZ";
    static constexpr const char* kFPropGetOffsetInternal    = "?GetOffset_Internal@FProperty@Unreal@RC@@QEAAAEAHXZ";
    static constexpr const char* kFPropGetArrayDim          = "?GetArrayDim@FProperty@Unreal@RC@@QEAAAEAHXZ";
    static constexpr const char* kFPropGetPropertyFlags     = "?GetPropertyFlags@FProperty@Unreal@RC@@QEAAAEAW4EPropertyFlags@23@XZ";
    static constexpr const char* kFPropGetSize              = "?GetSize@FProperty@Unreal@RC@@QEBAHXZ";

    // Typed Property Helpers (container-base bitmask bools, TObjectPtr-safe object props, inner array props;
    // zero raw TObjectPtr dereference via FStructProperty::GetStruct!)
    static constexpr const char* kFBoolGetInContainer       = "?GetPropertyValueInContainer@FBoolProperty@Unreal@RC@@QEAA_NPEBXH@Z";
    static constexpr const char* kFBoolSetInContainer       = "?SetPropertyValueInContainer@FBoolProperty@Unreal@RC@@QEAA@PEAX_NH@Z";
    static constexpr const char* kFObjGetPropVal            = "?GetObjectPropertyValue@FObjectPropertyBase@Unreal@RC@@QEBAPEAVUObject@23@PEBX@Z";
    static constexpr const char* kFObjSetPropVal            = "?SetObjectPropertyValue@FObjectPropertyBase@Unreal@RC@@QEBAXPEAXPEAVUObject@23@@Z";
    static constexpr const char* kFArrayGetInner            = "?GetInner@FArrayProperty@Unreal@RC@@QEAAAEAPEAVFProperty@23@XZ";

    // FString (UE4SS allocator-matched ctor/dtor)
    static constexpr const char* kFStringCtorW              = "??0FString@Unreal@RC@@QEAA@PEB_W@Z";
    static constexpr const char* kFStringCtorEmpty          = "??0FString@Unreal@RC@@QEAA@XZ";
    static constexpr const char* kFStringDtor               = "??1FString@Unreal@RC@@QEAA@XZ";

    // Optional Layer-1 Camera/Sequencer extensions & zero-serial weak guards (verified via AnalyzeHostPeImage when exported)
    static constexpr const char* kRegProcessEventPostId     = "?RegisterProcessEventPostCallback@Hook@Unreal@RC@@YA_KV?$function@$$A6AXAEAV?$TCallbackIterationData@X@Hook@Unreal@RC@@PEAVUObject@34@PEAVUFunction@34@PEAX@Z@std@@UFCallbackOptions@123@@Z";
    static constexpr const char* kFNameCtorW                = "??0FName@Unreal@RC@@QEAA@PEB_WW4EFindName@12@PEAX@Z";
    static constexpr const char* kFNameToString             = "?ToString@FName@Unreal@RC@@QEBA?BV?$basic_string@_WU?$char_traits@_W@std@@V?$allocator@_W@2@@std@@XZ";
    static constexpr const char* kUObjectGetInternalIndex   = "?GetInternalIndex@UObjectBase@Unreal@RC@@QEAAHXZ";
    static constexpr const char* kFUObjectItemGetSerial     = "?GetSerialNumber@FUObjectItem@Unreal@RC@@QEAAAEAHXZ";
    static constexpr const char* kUObjectGlobalsRegHook     = "?RegisterHook@UObjectGlobals@Unreal@RC@@YA?AU?$pair@HH@std@@PEAVUFunction@23@V?$function@$$A6AXAEAVUnrealScriptFunctionCallableContext@Unreal@RC@@PEAX@Z@5@1PEAX@Z";
    static constexpr const char* kUObjectGlobalsUnregHook   = "?UnregisterHook@UObjectGlobals@Unreal@RC@@YAXPEAVUFunction@23@U?$pair@HH@std@@@Z";
    static constexpr const char* kFFrameLocals              = "?Locals@FFrame@Unreal@RC@@QEAAAEAPEAEXZ";
};

} // namespace uecap::abi
