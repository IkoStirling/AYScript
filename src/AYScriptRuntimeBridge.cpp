// AYScriptRuntimeBridge.cpp - sol2-backed runtime for compiled Logia

// Windows headers (transitively included via AYEntity/components/AYEntity/components/AYEntity/components/AYEntity/components/ScriptComponent.h →
// AYCore.h) pollute `min` / `max` macros via <windows.h>. Define
// NOMINMAX before any system header is processed.
#ifndef NOMINMAX
#define NOMINMAX 1
#endif

#include "AYScript/ScriptRuntimeBridge.h"
#include "ScriptWorldFacade.h"
#include "ScriptTasks.h"
#include "ScriptDebugger.h"
#include "ScriptProjectEvents.h"
#include "ScriptMath.h"
#include "ScriptActorSync.h"
#include "ScriptPersistence.h"

#include "AYScript/LogiaEventBridge.h"
#include "AYScript/logia/Logia.h"
#include "AYScript/logia/LogiaPipeline.h"
#include "AYScript/logia/Package.h"
#include <AYEntity/components/ActorInstanceComponent.h>
#include <AYEntity/components/TransformComponent.h>
#include <AYEntity/EntityImpl.h>

#define SOL_ALL_SAFETIES_ON 1
#define SOL_SAFE_NUMERICS   1
#include <sol/sol.hpp>

#include <functional>

#include "AYLog/Channel.h"
#include "AYLog/Logger.h"

// LG-05 / S3.3: AYReflect introspection for `self.field` runtime
// reads/writes. lua_State* comes from sol2 via its bundled
// compat layer, so the lua_pushinteger/pop helpers below are
// visible without an extra `<lua.h>` include.
#include "AYReflect/IReflect.h"
#include "AYReflect.h"  // full TypeRegistryImpl definition

#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <cctype>
#include <regex>

namespace ayt::script
{

// ------------------------------------------------------------
// S3.6 (LG-06a) — compile cache plumbing
//
// Cache key: hash(source) XOR hash(ctx) XOR kLogiaPipelineVersion
// (folded through a prime multiplier to spread bits). The hash is
// stored directly as the map key (unordered_map<size_t, Entry>)
// because we only need hit/miss semantics — no enumeration, no
// collision-sensitive lookups by anything but the exact same input.
//
// Cache value: the generated Lua source. Also records whether the
// codegen succeeded so a cache hit on a previously-failing compile
// reproduces the diagnostic vector verbatim.
// ------------------------------------------------------------

std::size_t hashLogiaHostContext(const logia::LogiaHostContext& ctx)
{
    std::size_t h = static_cast<std::size_t>(ctx.kind);
    h ^= static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(ctx.hostType))
       + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h ^= (ctx.expectSelf ? 0xAAAAAAAAAAAAAAAAULL : 0)
       + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h ^= (ctx.strictInheritance ? 0x5555555555555555ULL : 0)
       + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h ^= (ctx.strictSemantics ? 0x3333333333333333ULL : 0);
    std::size_t schema = 0;
    for (const auto& [name, type] : ctx.actorProperties)
        schema ^= std::hash<std::string>{}(name) ^ (std::hash<std::string>{}(type) << 1);
    h ^= schema;
    h ^= std::hash<std::string>{}(ctx.sourcePath);
    h ^= std::hash<std::string>{}(ctx.assetRoot);
    for (const auto& [name, signature] : ctx.hostFunctions) {
        std::size_t entry = std::hash<std::string>{}(name) ^ std::hash<std::string>{}(signature.result);
        for (const auto& parameter : signature.parameters) entry = entry * 31 + std::hash<std::string>{}(parameter);
        h ^= entry;
    }
    for(const auto& [name,types]:ctx.projectEventSchemas) {
        std::size_t entry=std::hash<std::string>{}(name);
        for(const auto& type:types)entry=entry*31+std::hash<std::string>{}(type);
        h^=entry;
    }
    return h;
}

namespace {

// Hash the logia source string. std::hash<std::string> is process-
// local; the cache is per-bridge so collisions across runs aren't a
// concern (worst case: spuriously cache-miss, which is correct behavior).
std::size_t hashLogiaSource(const std::string& src)
{
    return std::hash<std::string>{}(src);
}

struct CompileCacheKey {
    std::string source;
    logia::LogiaHostKind kind = logia::LogiaHostKind::Component;
    const ayt::reflect::ITypeInfo* hostType = nullptr;
    bool expectSelf = false;
    bool strictInheritance = false;
    bool strictSemantics = false;
    std::unordered_map<std::string, std::string> actorProperties;
    std::unordered_map<std::string, logia::HostFunctionSignature> hostFunctions;
    std::unordered_map<std::string,std::vector<std::string>> projectEventSchemas;
    std::string sourcePath;
    std::string assetRoot;
    std::size_t pipelineVersion = kLogiaPipelineVersion;

    bool operator==(const CompileCacheKey&) const = default;
};

struct CompileCacheKeyHash {
    std::size_t operator()(const CompileCacheKey& key) const noexcept
    {
        logia::LogiaHostContext ctx{
            key.kind, key.hostType, key.expectSelf, key.strictInheritance};
        ctx.strictSemantics = key.strictSemantics;
        ctx.actorProperties = key.actorProperties;
        ctx.hostFunctions = key.hostFunctions;
        ctx.projectEventSchemas=key.projectEventSchemas;
        ctx.sourcePath = key.sourcePath; ctx.assetRoot = key.assetRoot;
        std::size_t hash = hashLogiaSource(key.source);
        hash ^= hashLogiaHostContext(ctx) + 0x9E3779B97F4A7C15ULL
              + (hash << 6) + (hash >> 2);
        hash ^= key.pipelineVersion + 0x9E3779B97F4A7C15ULL
              + (hash << 6) + (hash >> 2);
        return hash;
    }
};

CompileCacheKey makeCacheKey(const std::string& src,
                             const logia::LogiaHostContext& ctx)
{
    return CompileCacheKey{src, ctx.kind, ctx.hostType, ctx.expectSelf,
                           ctx.strictInheritance, ctx.strictSemantics, ctx.actorProperties, ctx.hostFunctions, ctx.projectEventSchemas, ctx.sourcePath, ctx.assetRoot, kLogiaPipelineVersion};
}

} // namespace

// ------------------------------------------------------------
// Engine API mocks
//
// S1 shipped minimal stubs so the codegen output can be exercised
// end-to-end. S3.5 replaces these with real-input plumbing:
//
//   - `time.delta` / `time.total` now read from the bridge's
//     `tickAmbient(dt)` accumulator, which ScriptSubSystem drives
//     with the authoritative scaled delta from GameLoop. No more
//     zero-everywhere mock.
//   - `input.is_pressed` / `input.is_just_pressed` now route
//     through an injectable InputProvider*; default is the
//     MockInputProvider below (jump-only). Production hosts can
//     plug in a real AYDevice / OS-level poll by calling
//     setInputProvider().
//
// Keeping a mock as the default keeps AYScript_Test headless-
// runnable on CI without an HWND.
// ------------------------------------------------------------

namespace {

// S5 ED-03 (2026-07-15): file-local helper forward declaration.
// Defined after `LogiaRuntimeBridge::callLifecycle` so it can
// read the bridge's `sourceMaps` map by reference (rather than
// threading it through every call site). Forward declaring here
// keeps `callLifecycle`'s body referring to it without ordering
// constraints during compilation.
logia::SourceLocation translateLuaErrorToLogia(
    const std::string& scriptName,
    const std::string& luaMessage,
    const std::unordered_map<std::string, logia::LogiaSourceMap>& sourceMaps);

class MockInputProvider final
    : public ayt::script::LogiaRuntimeBridge::InputProvider {
public:
    bool isPressed(const std::string& key) const override {
        // Mimics S1 behavior so legacy unittests remain stable;
        // only the named jump key is treated as held.
        return key == "jump";
    }
    bool isJustPressed(const std::string& /*key*/) const override {
        return false;
    }
    // INT-03 (2026-07-15): S1 had no axis / release-edge concept;
    // safe defaults so legacy tests that never call setInputProvider
    // keep reading zero / false. Real AYDevice wiring lives in
    // DeviceInputProvider (AYDeviceSubSystem target).
    float getAxisValue(const std::string& /*key*/) const override {
        return 0.0f;
    }
    bool isJustReleased(const std::string& /*key*/) const override {
        return false;
    }
    // M1 (2026-07-15): mock 2-axis read returns the safe default
    // path — false (unbound) so the Logia-side lambda falls back to
    // {0, 0}. Mock has no concept of vec2 binding by design; tests
    // that exercise non-zero vec2 install a custom provider.
    bool getAxisValue2D(const std::string& /*key*/,
                        double& outX, double& outY) const override {
        outX = 0.0;
        outY = 0.0;
        return false;
    }
};

MockInputProvider g_defaultInputProvider;

// ------------------------------------------------------------
// S3.10 — AYReflect primitive type registration.
//
// The codegen rewrite for `self.<primitiveField>` and the bridge's
// `pushFieldPrimitive` both gate on the field's stored ITypeInfo*
// (not just its name). Built-in primitives (int, float, bool, ...)
// aren't registered by AYReflect's static-init macros — consumers
// are expected to register them somewhere. AYScript registers them
// here so any host (Component, System, Tool) that emits
// `ayt_reflect_get_field(self, "<Type>", "<primitiveField>")` finds
// a non-null ITypeInfo and the bridge can `lua_pushnumber` the right
// primitive type. Idempotent (findType() guard) so multiple bridge
// instances don't double-register.
// ------------------------------------------------------------

template <typename T>
void registerPrimitiveIfMissing(const char* name)
{
    using ayt::reflect::TypeRegistryImpl;
    auto& reg = TypeRegistryImpl::instance();
    if (reg.findType(name) != nullptr) return;
    auto* info = new ayt::reflect::TypeInfoImpl<T>(
        name,
        ayt::reflect::detail::defaultCreate<T>,
        ayt::reflect::detail::defaultDestroy<T>,
        ayt::reflect::detail::defaultCopy<T>);
    reg.registerTypeInfo(name, info);
}

void ensureBuiltinTypesRegistered()
{
    registerPrimitiveIfMissing<int32_t>("int");
    registerPrimitiveIfMissing<int32_t>("Int32");
    registerPrimitiveIfMissing<int64_t>("Int64");
    registerPrimitiveIfMissing<float>("float");
    registerPrimitiveIfMissing<float>("Float32");
    registerPrimitiveIfMissing<double>("double");
    registerPrimitiveIfMissing<double>("Float64");
    registerPrimitiveIfMissing<bool>("bool");
    registerPrimitiveIfMissing<bool>("Bool");
}

} // namespace

// ------------------------------------------------------------
// LG-05 / S3.3 — AYReflect-backed self.field read/write
// ------------------------------------------------------------
// Logia codegen routes `self.field` accesses through these plain
// `lua_CFunction` globals. Lua passes `self` as lightuserdata
// (= ScriptComponent*) plus two string args: the host type name
// (= the `script Name { … }` declaration) and the field name.
// The bridge looks up the IFieldInfo in AYReflect's TypeRegistry
// and reads/writes through the field's stored offset.
//
// Name-keyed instead of typeid-keyed because the codegen only
// knows the host *name* (a string). Lifetime: IFieldInfo* lives
// in the registry which is process-scope; fieldCache() below
// retains pointers indefinitely but they never get freed.
// ------------------------------------------------------------

// Forward decl: shared leaf primitive-store used by the single-hop
// `ayt_reflect_set_field_c` (S3.10) and the chain variant
// `ayt_reflect_set_field_chain_c` (S3.11).
int storeFieldPrimitive(lua_State* L,
                        const ayt::reflect::IFieldInfo* field,
                        void* fieldPtr,
                        int valueStackIdx);

struct FieldKey {
    std::string typeName;
    std::string fieldName;
    bool operator==(const FieldKey& o) const {
        return typeName == o.typeName && fieldName == o.fieldName;
    }
};
struct FieldKeyHash {
    size_t operator()(const FieldKey& k) const {
        return std::hash<std::string>{}(k.typeName) ^
               (std::hash<std::string>{}(k.fieldName) << 1);
    }
};
std::unordered_map<FieldKey, const ayt::reflect::IFieldInfo*, FieldKeyHash>& fieldCache()
{
    static std::unordered_map<FieldKey, const ayt::reflect::IFieldInfo*, FieldKeyHash> c;
    return c;
}

std::mutex& fieldCacheMutex()
{
    static std::mutex m;
    return m;
}

const ayt::reflect::IFieldInfo* lookupField(const std::string& typeName,
                                            const std::string& fieldName)
{
    std::lock_guard<std::mutex> lock(fieldCacheMutex());
    FieldKey k{typeName, fieldName};
    auto& cache = fieldCache();
    auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    auto* typeInfo = ayt::reflect::TypeRegistryImpl::instance().findType(typeName.c_str());
    if (!typeInfo) return nullptr;
    // R3.5: exact match first, then m_/b_ prefix strip (Logia `self.hp`
    // → C++ field `m_hp`).
    auto* field = ayt::reflect::findFieldNormalized(typeInfo, fieldName.c_str());
    if (!field) return nullptr;
    cache[k] = field;
    return field;
}

// =====================================================================
// S3.12 / track R2 §5.7.4 — method-call reflect lookup
// =====================================================================
// Mirrors the field cache shape. The bridge holds (typeName, methodName)
// keys against a global IMethodInfo* registry. The cache is per-process
// (function-local static); the AYScript runtime's lifetime is the
// program's, so the map is also program-lifetime.
struct MethodKey {
    std::string typeName;
    std::string methodName;
    bool operator==(const MethodKey& o) const {
        return typeName == o.typeName && methodName == o.methodName;
    }
};
struct MethodKeyHash {
    size_t operator()(const MethodKey& k) const {
        return std::hash<std::string>{}(k.typeName) ^
               (std::hash<std::string>{}(k.methodName) << 1);
    }
};
std::unordered_map<MethodKey, const ayt::reflect::IMethodInfo*, MethodKeyHash>& methodCache()
{
    static std::unordered_map<MethodKey, const ayt::reflect::IMethodInfo*, MethodKeyHash> c;
    return c;
}

std::mutex& methodCacheMutex()
{
    static std::mutex m;
    return m;
}

const ayt::reflect::IMethodInfo* lookupMethod(const std::string& typeName,
                                              const std::string& methodName)
{
    std::lock_guard<std::mutex> lock(methodCacheMutex());
    MethodKey k{typeName, methodName};
    auto& cache = methodCache();
    auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    auto* typeInfo = ayt::reflect::TypeRegistryImpl::instance().findType(typeName.c_str());
    if (!typeInfo) return nullptr;
    auto* method = typeInfo->findMethod(methodName.c_str());
    if (!method) return nullptr;
    cache[k] = method;
    return method;
}

// Push a primitive (int/float/bool/double/int64) or a nested-struct
// sub-table onto the Lua stack from a `void*` field pointer.
//
// Primitive dispatch (the S3.3 / S3.10 path) returns 1 after a single
// lua_push*. The R4.0 nested-struct branch builds a Lua table at the
// top of the stack with one entry per primitive leaf and returns 1;
// the chain-helper code that handles intermediate hops
// (ayt_reflect_*_field_chain_c) already calls this helper for leaves,
// so the same recursive structure automatically applies to nested
// chains too. Returns 0 on truly unknown or unregistered field types.
//
// Used by `ayt_reflect_get_field_c` (single hop) and the chain
// leaf helper `ayt_reflect_get_field_chain_c`. The R3.12+R3 struct
// return path also walks this for sub-fields.
int pushFieldPrimitive(lua_State* L, const ayt::reflect::IFieldInfo* field, void* fieldPtr)
{
    auto* type = field->getType();
    if (!type) return 0;
    const char* tname = type->getName();
    if (!tname) return 0;
    auto eq = [tname](const char* n) { return std::strcmp(tname, n) == 0; };
    if (eq("int") || eq("Int32") || eq("int32_t")) {
        lua_pushinteger(L, static_cast<lua_Integer>(*static_cast<int32_t*>(fieldPtr)));
        return 1;
    }
    if (eq("float") || eq("Float32")) {
        lua_pushnumber(L, static_cast<lua_Number>(*static_cast<float*>(fieldPtr)));
        return 1;
    }
    if (eq("bool") || eq("Bool")) {
        lua_pushboolean(L, *static_cast<bool*>(fieldPtr));
        return 1;
    }
    if (eq("double") || eq("Float64")) {
        lua_pushnumber(L, static_cast<lua_Number>(*static_cast<double*>(fieldPtr)));
        return 1;
    }
    if (eq("Int64") || eq("int64_t")) {
        lua_pushinteger(L, static_cast<lua_Integer>(*static_cast<int64_t*>(fieldPtr)));
        return 1;
    }
    // std::string leaf field. fieldPtr addresses a live object: host
    // instances are already constructed and method struct arguments are
    // allocated through ITypeInfo::create().
    if (eq("std::string")) {
        const std::string* sp = static_cast<const std::string*>(fieldPtr);
        lua_pushlstring(L, sp->data(), sp->size());
        return 1;
    }
    // R4.0 — nested struct field: build a Lua sub-table with one
    // entry per primitive leaf (recursive for deeper nesting). The
    // same primitive dispatch above handles leaves at any depth.
    // R3.5: Lua table keys use normalizeFieldName so Logia reads
    // `s.hp` when the C++ field is `m_hp`. Container (vector/array)
    // sub-fields still fail closed until R4.1+.
    if (type->getFieldCount() > 0) {
        lua_newtable(L);
        int subTableIdx = lua_gettop(L);
        size_t subCount = type->getFieldCount();
        for (size_t si = 0; si < subCount; ++si) {
            auto* sub = type->getField(si);
            if (!sub) continue;
            if (!ayt::reflect::isScriptReadable(sub, type)) continue;
            const char* subName = sub->getName();
            if (!subName) continue;
            void* subPtr = sub->get(fieldPtr);
            if (pushFieldPrimitive(L, sub, subPtr) == 1) {
                lua_pushstring(L, ayt::reflect::normalizeFieldName(subName));
                // Settable key+value into the captured `subTableIdx`
                // (relative-to-absolute anchor) so deep nesting works
                // regardless of how deep the call stack sits on the
                // Lua stack.
                lua_settable(L, subTableIdx);
            } else {
                if (lua_gettop(L) > 0 && lua_isnil(L, -1)) {
                    lua_pop(L, 1);
                }
            }
        }
        return 1;
    }
    return 0;
}

int ayt_reflect_get_field_c(lua_State* L)
{
    if (!lua_islightuserdata(L, 1) || !lua_isstring(L, 2) || !lua_isstring(L, 3)) {
        lua_pushnil(L);
        return 1;
    }
    void* selfPtr = lua_touserdata(L, 1);
    std::string typeName = lua_tostring(L, 2);
    std::string fieldName = lua_tostring(L, 3);

    auto* field = lookupField(typeName, fieldName);
    if (!field || selfPtr == nullptr) {
        lua_pushnil(L);
        return 1;
    }
    // R1: ScriptVisible opt-in — invisible fields read as nil.
    auto& reg = ayt::reflect::TypeRegistryImpl::instance();
    auto* ownerType = reg.findType(typeName.c_str());
    if (!ayt::reflect::isScriptReadable(field, ownerType)) {
        ayt::log::warn("ayt_reflect_get_field: %s.%s not ScriptVisible",
                       typeName.c_str(), fieldName.c_str());
        lua_pushnil(L);
        return 1;
    }
    void* fieldPtr = field->get(selfPtr);
    if (pushFieldPrimitive(L, field, fieldPtr) == 0) {
        lua_pushnil(L);
    }
    return 1;
}

int ayt_reflect_set_field_c(lua_State* L)
{
    if (!lua_islightuserdata(L, 1) || !lua_isstring(L, 2) || !lua_isstring(L, 3)) {
        return 0;
    }
    void* selfPtr = lua_touserdata(L, 1);
    std::string typeName = lua_tostring(L, 2);
    std::string fieldName = lua_tostring(L, 3);

    auto* field = lookupField(typeName, fieldName);
    if (!field || selfPtr == nullptr) {
        ayt::log::error("ayt_reflect_set_field: %s.%s (no field or null self)",
                        typeName.c_str(), fieldName.c_str());
        return 0;
    }
    // R1: ScriptReadOnly / BlueprintReadOnly — log + no-op.
    if (!ayt::reflect::isScriptWritable(field)) {
        ayt::log::warn("ayt_reflect_set_field: %s.%s is ScriptReadOnly (ignored)",
                       typeName.c_str(), fieldName.c_str());
        return 0;
    }
    auto& reg = ayt::reflect::TypeRegistryImpl::instance();
    auto* ownerType = reg.findType(typeName.c_str());
    if (!ayt::reflect::isScriptReadable(field, ownerType)) {
        ayt::log::warn("ayt_reflect_set_field: %s.%s not ScriptVisible (ignored)",
                       typeName.c_str(), fieldName.c_str());
        return 0;
    }
    void* fieldPtr = field->get(selfPtr);
    if (storeFieldPrimitive(L, field, fieldPtr, 4) == 0) {
        ayt::log::error("ayt_reflect_set_field: %s.%s (unsupported or null type)",
                        typeName.c_str(), fieldName.c_str());
        return 0;
    }
    return 0;
}

// S3.11 — extract the leaf primitive-store switch from
// ayt_reflect_set_field_c so the chain helper can reuse it. Returns
// 1 on success, 0 on unknown type / null type.
//
// `valueStackIdx` is the absolute Lua stack index of the value to
// store. Callers must validate `valueStackIdx <= lua_gettop(L)` before
// calling.
//
// Nested struct field: when the field's type has its own
// fields (getFieldCount() > 0), `valueStackIdx` must point at a Lua
// table. Sub-fields are written directly into fieldPtr, which must reference
// a live constructed object.
int storeFieldPrimitive(lua_State* L,
                        const ayt::reflect::IFieldInfo* field,
                        void* fieldPtr,
                        int valueStackIdx)
{
    auto* type = field->getType();
    if (!type) return 0;
    const char* tname = type->getName();
    if (!tname) return 0;
    auto eq = [tname](const char* n) { return std::strcmp(tname, n) == 0; };

    if (eq("int") || eq("Int32") || eq("int32_t")) {
        *static_cast<int32_t*>(fieldPtr) =
            static_cast<int32_t>(lua_tointeger(L, valueStackIdx));
        return 1;
    }
    if (eq("float") || eq("Float32")) {
        *static_cast<float*>(fieldPtr) =
            static_cast<float>(lua_tonumber(L, valueStackIdx));
        return 1;
    }
    if (eq("bool") || eq("Bool")) {
        *static_cast<bool*>(fieldPtr) = (lua_toboolean(L, valueStackIdx) != 0);
        return 1;
    }
    if (eq("double") || eq("Float64")) {
        *static_cast<double*>(fieldPtr) =
            static_cast<double>(lua_tonumber(L, valueStackIdx));
        return 1;
    }
    if (eq("Int64") || eq("int64_t")) {
        *static_cast<int64_t*>(fieldPtr) =
            static_cast<int64_t>(lua_tointeger(L, valueStackIdx));
        return 1;
    }
    // std::string write into a live constructed field.
    if (eq("std::string")) {
        const char* s = lua_tostring(L, valueStackIdx);
        *static_cast<std::string*>(fieldPtr) = (s ? s : "");
        return 1;
    }
    // R4.0 / R3.5 — nested struct write. Lua-side value must be a table.
    // Write each present key directly into the live fieldPtr (no
    // memset+memcpy). Keys accept either the C++ field name or its
    // normalizeFieldName form (`m_hp` / `hp`).
    if (type->getFieldCount() > 0) {
        if (!lua_istable(L, valueStackIdx)) {
            return 0;
        }
        size_t subCount = type->getFieldCount();
        for (size_t si = 0; si < subCount; ++si) {
            auto* sub = type->getField(si);
            if (!sub) continue;
            if (!ayt::reflect::isScriptReadable(sub, type)
                || !ayt::reflect::isScriptWritable(sub)) {
                continue;
            }
            const char* subName = sub->getName();
            if (!subName) continue;
            const char* normName = ayt::reflect::normalizeFieldName(subName);
            lua_getfield(L, valueStackIdx, subName);
            if (lua_isnil(L, -1) && normName != subName) {
                lua_pop(L, 1);
                lua_getfield(L, valueStackIdx, normName);
            }
            if (!lua_isnil(L, -1)) {
                void* subPtr = sub->get(fieldPtr);
                storeFieldPrimitive(L, sub, subPtr, /*valueStackIdx=*/-1);
            }
            lua_pop(L, 1);
        }
        return 1;
    }
    return 0;
}

// S3.11 — multi-hop struct chain read.
//
// Lua args:
//   arg 1        self:lightuserdata
//   arg 2        rootType:string (the script's host type name)
//   arg 3..N     one or more field names (root→leaf order)
//
// Walk: for i = 3..N-1 the field at index i is an *intermediate*
// hop whose type resolves to the next hop's typeName; the last field
// (arg N) is the leaf primitive. Intermediate hops use
// field->get(selfPtr) to advance the pointer + re-derive the next
// typeName from field->getType()->getName(). The leaf hop reuses
// pushFieldPrimitive (existing S3.10 dispatch).
//
// Returns nil on any unknown field / null self / type-name miss —
// mirrors the S3.10 fail-safe so a typo in the codegen-emitted chain
// doesn't crash the runtime.
int ayt_reflect_get_field_chain_c(lua_State* L)
{
    int nargs = lua_gettop(L);
    if (nargs < 4 || !lua_islightuserdata(L, 1) || !lua_isstring(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    // Validate every arg is a string.
    for (int i = 3; i <= nargs; ++i) {
        if (!lua_isstring(L, i)) {
            lua_pushnil(L);
            return 1;
        }
    }
    void* ptr = lua_touserdata(L, 1);
    std::string typeName = lua_tostring(L, 2);

    // Intermediate hops (3..nargs-1): each lookupField advances the
    // pointer; the field's getType() name feeds the next lookup.
    for (int i = 3; i < nargs; ++i) {
        std::string fieldName = lua_tostring(L, i);
        auto* field = lookupField(typeName, fieldName);
        if (!field || ptr == nullptr) {
            lua_pushnil(L);
            return 1;
        }
        auto& reg = ayt::reflect::TypeRegistryImpl::instance();
        auto* ownerType = reg.findType(typeName.c_str());
        if (!ayt::reflect::isScriptReadable(field, ownerType)) {
            lua_pushnil(L);
            return 1;
        }
        ptr = field->get(ptr);
        auto* fieldType = field->getType();
        if (!fieldType || !fieldType->getName()) {
            lua_pushnil(L);
            return 1;
        }
        typeName = fieldType->getName();
    }

    // Leaf hop.
    std::string leafName = lua_tostring(L, nargs);
    auto* leaf = lookupField(typeName, leafName);
    if (!leaf || ptr == nullptr) {
        lua_pushnil(L);
        return 1;
    }
    auto& reg = ayt::reflect::TypeRegistryImpl::instance();
    auto* ownerType = reg.findType(typeName.c_str());
    if (!ayt::reflect::isScriptReadable(leaf, ownerType)) {
        lua_pushnil(L);
        return 1;
    }
    void* leafPtr = leaf->get(ptr);
    if (pushFieldPrimitive(L, leaf, leafPtr) == 0) {
        lua_pushnil(L);
    }
    return 1;
}

// S3.11 — multi-hop struct chain write.
//
// Lua args:
//   arg 1          self:lightuserdata
//   arg 2          rootType:string
//   arg 3..N-1     one or more field names (root→leaf order)
//   arg N          value to store at the leaf
//
// Same walk as the get chain. The leaf hop dispatches on the
// field's ITypeInfo name to write the Lua value at the leaf
// address; intermediate hops are read-only offset math.
int ayt_reflect_set_field_chain_c(lua_State* L)
{
    int nargs = lua_gettop(L);
    // Minimum: (self, rootType, field1, value) -> 4 args.
    if (nargs < 4 || !lua_islightuserdata(L, 1) || !lua_isstring(L, 2)) {
        return 0;
    }
    for (int i = 3; i < nargs; ++i) {
        if (!lua_isstring(L, i)) {
            ayt::log::error("ayt_reflect_set_field_chain: non-string field name");
            return 0;
        }
    }
    int valueIdx = nargs;
    void* ptr = lua_touserdata(L, 1);
    std::string typeName = lua_tostring(L, 2);

    // Intermediate hops (3..nargs-2): same walk as get_chain. The
    // leaf field name is at index (nargs - 1).
    int lastFieldIdx = nargs - 1;
    for (int i = 3; i < lastFieldIdx; ++i) {
        std::string fieldName = lua_tostring(L, i);
        auto* field = lookupField(typeName, fieldName);
        if (!field || ptr == nullptr) {
            ayt::log::error("ayt_reflect_set_field_chain: %s.%s (unknown)",
                            typeName.c_str(), fieldName.c_str());
            return 0;
        }
        auto& reg = ayt::reflect::TypeRegistryImpl::instance();
        auto* ownerType = reg.findType(typeName.c_str());
        if (!ayt::reflect::isScriptReadable(field, ownerType)) {
            ayt::log::warn("ayt_reflect_set_field_chain: %s.%s not ScriptVisible",
                           typeName.c_str(), fieldName.c_str());
            return 0;
        }
        ptr = field->get(ptr);
        auto* fieldType = field->getType();
        if (!fieldType || !fieldType->getName()) {
            return 0;
        }
        typeName = fieldType->getName();
    }

    std::string leafName = lua_tostring(L, lastFieldIdx);
    auto* leaf = lookupField(typeName, leafName);
    if (!leaf || ptr == nullptr) {
        ayt::log::error("ayt_reflect_set_field_chain: %s.%s (unknown leaf)",
                        typeName.c_str(), leafName.c_str());
        return 0;
    }
    if (!ayt::reflect::isScriptWritable(leaf)) {
        ayt::log::warn("ayt_reflect_set_field_chain: %s.%s is ScriptReadOnly (ignored)",
                       typeName.c_str(), leafName.c_str());
        return 0;
    }
    auto& reg = ayt::reflect::TypeRegistryImpl::instance();
    auto* ownerType = reg.findType(typeName.c_str());
    if (!ayt::reflect::isScriptReadable(leaf, ownerType)) {
        ayt::log::warn("ayt_reflect_set_field_chain: %s.%s not ScriptVisible (ignored)",
                       typeName.c_str(), leafName.c_str());
        return 0;
    }
    void* leafPtr = leaf->get(ptr);
    if (storeFieldPrimitive(L, leaf, leafPtr, valueIdx) == 0) {
        ayt::log::error("ayt_reflect_set_field_chain: %s.%s (unsupported leaf type)",
                        typeName.c_str(), leafName.c_str());
        return 0;
    }
    return 0;
}

// =====================================================================
// S3.12 (track R2 §5.7.4) — self.method(args) reflect call bridge
// =====================================================================
// Lua args:
//   arg 1          self:lightuserdata (the C++ host pointer)
//   arg 2          typeName:string ("<Type>" — AYReflect registry name)
//   arg 3          methodName:string
//   arg 4..N       zero or more primitive args
//
// Returns:
//   - For void methods: nothing on the stack (return value 0).
//   - For primitive-return methods: pushes one Lua value (int/float/
//     bool/double/int64) and returns 1.
//
// Errors:
//   - If the method is unknown or arg count mismatches, pushes nil
//     and returns 1 (fails closed — Logia scripts do not crash on
//     reflection miss; the analyzer would have caught the unknown
//     name earlier in compile-time reflection).
//
// Argument / return type tags recognized (mirrors pushFieldPrimitive
// dispatch in §S3.10 — see above): "int"/"Int32", "float"/"Float32",
// "bool"/"Bool", "double"/"Float64", "Int64".
// =====================================================================
// S3.12 (track R2 §5.7.4) — self.method(args) reflect call bridge
// =====================================================================
// S3.12+R3 extends the S3.12 dispatch to support:
//   - std::string args + return (R3)
//   - const-ref / const-ptr args to arbitrary types (R3) —
//     bridge heap-allocates the target T, fills fields from a
//     Lua table via field-by-field marshalling, passes &T.
//   - by-value struct return (R3) — bridge reads fields via
//     pushFieldPrimitive and builds a Lua table.
//   - enum args / return (R3) — int-cast on the underlying type.
//
// Slot convention (uniform):
//   args[I] = pointer to a heap- or stack-allocated value matching
//   the parameter's PMF type. readArg in MethodInfoImpl dereferences.
//   Primitives live in stack-allocated 8-byte slots. std::string
//   and struct args live in heap-allocated slots; the cleanup
//   queue (`cleanupQueue`) holds delete lambdas run unconditionally
//   after invoke() returns. Const-ref / const-ptr args reuse the
//   same heap slot; the PMF takes a reference/pointer into it.
//
// Limitations (R3.0):
//   - std::string fields inside a struct fail closed (pushField-
//     Primitive / storeFieldPrimitive reject std::string; pushed
//     to R3.5 with placement-new design).
//   - Table-literal in arg position requires pre-assigned `local`.
//   - No nested struct fields inside struct args/return.
//   - No std::vector / std::array args (track R4).
// =====================================================================
int ayt_reflect_call_method_c(lua_State* L)
{
    int nargs = lua_gettop(L);
    if (nargs < 3 || !lua_islightuserdata(L, 1) || !lua_isstring(L, 2) || !lua_isstring(L, 3)) {
        lua_pushnil(L);
        return 1;
    }
    void* selfPtr = lua_touserdata(L, 1);
    std::string typeName   = lua_tostring(L, 2);
    std::string methodName = lua_tostring(L, 3);

    auto* method = lookupMethod(typeName, methodName);
    if (!method || selfPtr == nullptr) {
        ayt::log::error("ayt_reflect_call_method: %s.%s (no method or null self)",
                        typeName.c_str(), methodName.c_str());
        lua_pushnil(L);
        return 1;
    }

    const size_t expected = method->getParamCount();
    int got = nargs - 3;
    if (static_cast<size_t>(got) != expected) {
        ayt::log::error("ayt_reflect_call_method: %s.%s (arg count mismatch: expected %zu, got %d)",
                        typeName.c_str(), methodName.c_str(), expected, got);
        lua_pushnil(L);
        return 1;
    }
    for (size_t i = 0; i < expected; ++i) {
        auto* paramType = method->getParamType(i);
        if (!paramType || !paramType->getName()) {
            ayt::log::error(
                "ayt_reflect_call_method: %s.%s parameter %zu has no registered type",
                typeName.c_str(), methodName.c_str(), i);
            lua_pushnil(L);
            return 1;
        }
    }

    // Per-call slot container. Stack slots for primitives (8 bytes
    // each — sufficient for int/Int32/float/Float32/bool/Bool/double/
    // Float64/Int64 and the underlying types of enums). Heap slots
    // for std::string and structs (lifetime managed by cleanupQueue).
    std::vector<uint64_t> argSlots(expected, 0);
    std::vector<const void*> argPtrs(expected, nullptr);

    // Cleanup queue — every heap allocation registered here is freed
    // after invoke() returns, regardless of whether invoke succeeded.
    // R4.1c: deleter is std::function<void(void*)> (was: raw C function
    // pointer) so per-call captures (e.g. the [cap] capture in
    // std::array<std::string, N> placement-new cleanup) can travel with
    // the slot. Stateless lambdas and raw function pointers convert
    // implicitly — all existing callers stay source-compatible.
    struct HeapSlot {
        void* ptr = nullptr;
        std::function<void(void*)> deleter;
    };
    std::vector<HeapSlot> cleanup;
    auto registerCleanup = [&](void* p, std::function<void(void*)> d) {
        cleanup.push_back({p, std::move(d)});
    };
    struct ScopeGuard {
        std::vector<HeapSlot>* q;
        ~ScopeGuard() {
            for (auto& s : *q) {
                if (s.ptr && s.deleter) s.deleter(s.ptr);
            }
        }
    } guard{&cleanup};

    // Marshal each Lua arg into its slot. Dispatch is by ITypeInfo
    // tag. Note: MethodInfoImpl's readArg dereferences args[I] as
    // the appropriate PMF parameter type — see
    // AYScript/logia/AYScript/logia/AYScript/logia/AYScript/logia/MethodInfoImpl.h file-level comment.
    for (size_t i = 0; i < expected; ++i) {
        int stackIdx = static_cast<int>(i) + 4;
        auto* paramType = method->getParamType(i);
        const char* tname = paramType->getName();

        // S3.12 + R3 primitive dispatch: write the value into the
        // stack slot and set argPtrs[i] = &argSlots[i].
        // R3 dispatch: heap-allocate std::string or struct, fill
        // from the Lua table, and set argPtrs[i] = heap pointer.
        if (std::strcmp(tname, "int") == 0 || std::strcmp(tname, "Int32") == 0
            || std::strcmp(tname, "int32_t") == 0) {
            int32_t v = static_cast<int32_t>(lua_tointeger(L, stackIdx));
            std::memcpy(&argSlots[i], &v, sizeof(int32_t));
            argPtrs[i] = &argSlots[i];
        } else if (std::strcmp(tname, "float") == 0 || std::strcmp(tname, "Float32") == 0) {
            float v = static_cast<float>(lua_tonumber(L, stackIdx));
            std::memcpy(&argSlots[i], &v, sizeof(float));
            argPtrs[i] = &argSlots[i];
        } else if (std::strcmp(tname, "bool") == 0 || std::strcmp(tname, "Bool") == 0) {
            uint8_t v = lua_toboolean(L, stackIdx) ? 1u : 0u;
            std::memcpy(&argSlots[i], &v, sizeof(uint8_t));
            argPtrs[i] = &argSlots[i];
        } else if (std::strcmp(tname, "double") == 0 || std::strcmp(tname, "Float64") == 0) {
            double v = lua_tonumber(L, stackIdx);
            std::memcpy(&argSlots[i], &v, sizeof(double));
            argPtrs[i] = &argSlots[i];
        } else if (std::strcmp(tname, "Int64") == 0) {
            int64_t v = static_cast<int64_t>(lua_tointeger(L, stackIdx));
            std::memcpy(&argSlots[i], &v, sizeof(int64_t));
            argPtrs[i] = &argSlots[i];
        } else if (std::strcmp(tname, "std::string") == 0) {
            // S3.12+R3: heap-allocate std::string. The PMF gets a
            // copy via readArg's std::string branch. Bridge frees
            // after invoke().
            const char* s = lua_tostring(L, stackIdx);
            auto* sp = new std::string(s ? s : "");
            argPtrs[i] = sp;
            registerCleanup(sp, [](void* p) { delete static_cast<std::string*>(p); });
        } else if (dynamic_cast<ayt::reflect::IEnumTypeInfo*>(paramType)) {
            // R3.5: registered enum — typed path. Wire format is the
            // underlying integer (same bytes MethodInfoImpl::readArg
            // expects). Unregistered enums still hit the int fallback
            // below when paramType is nullptr / underlying int.
            int32_t v = static_cast<int32_t>(lua_tointeger(L, stackIdx));
            std::memcpy(&argSlots[i], &v, sizeof(int32_t));
            argPtrs[i] = &argSlots[i];
        } else if (paramType && paramType->getFieldCount() > 0) {
            // Struct arg (including non-const T& / T* out params). Construct
            // the real C++ object through reflection, then fill its live
            // fields from the Lua table. Raw operator-new + memset is invalid
            // for non-trivial members such as std::string/vector and bypasses
            // user constructors and destructors.
            // Lua table key = C++ field name (exact match, camelCase
            // both sides — see design.md §5.7.4 R3 conventions).
            void* mem = paramType->create();
            if (!mem) {
                ayt::log::error(
                    "ayt_reflect_call_method: %s.%s parameter %zu type '%s' could not be constructed",
                    typeName.c_str(), methodName.c_str(), i, paramType->getName());
                lua_pushnil(L);
                return 1;
            }
            auto* constructedType = paramType;
            registerCleanup(mem, [constructedType](void* p) {
                constructedType->destroy(p);
            });
            size_t fieldCount = paramType->getFieldCount();
            for (size_t fi = 0; fi < fieldCount; ++fi) {
                auto* field = paramType->getField(fi);
                if (!field) continue;
                lua_getfield(L, stackIdx, field->getName());
                if (!lua_isnil(L, -1)) {
                    // storeFieldPrimitive reads from top of stack.
                    void* fieldPtr = field->get(mem);
                    storeFieldPrimitive(L, field, fieldPtr, /*valueStackIdx=*/-1);
                }
                lua_pop(L, 1);
            }
            argPtrs[i] = mem;
        } else if (auto* containerType = dynamic_cast<ayt::reflect::IContainerTypeInfo*>(paramType)) {
            // R4.1 (2026-07-13): std::vector<T> / std::array<T, N>
            // arg. Lua-side: a 1-indexed table. Bridge:
            //   - Lua top-of-stack is a table; lua_len gives N.
            //   - For std::vector (isFixedSize()==false): heap-alloc
            //     a vector and push_back per element.
            //   - For std::array (isFixedSize()==true): clamp N to
            //     the compile-time size; raw-byte-write per element.
            //   - Heap-allocate the container so readArg can take a
            //     pointer; cleanup queue deletes it after invoke.
            //
            // R4.1 element-type scope: int / float only. Other
            // element types (bool / double / struct / std::string)
            // fall through to nullptr and the PMF observes a
            // default-constructed container — a future R4.1b would
            // route struct elements through pushFieldPrimitive's
            // struct path.
            auto* elementType = containerType->getElementType();
            size_t luaLen = 0;
            if (lua_istable(L, stackIdx)) {
                lua_len(L, stackIdx);
                luaLen = static_cast<size_t>(lua_tointeger(L, -1));
                lua_pop(L, 1);
            }

            if (!elementType) {
                ayt::log::error(
                    "ayt_reflect_call_method: %s.%s parameter %zu has no container element type",
                    typeName.c_str(), methodName.c_str(), i);
                lua_pushnil(L);
                return 1;
            } else {
                const char* ename = elementType->getName();
                const bool elemIsInt    = (ename && (std::strcmp(ename, "int") == 0
                    || std::strcmp(ename, "Int32") == 0 || std::strcmp(ename, "int32_t") == 0));
                const bool elemIsFloat  = (ename && (std::strcmp(ename, "float") == 0 || std::strcmp(ename, "Float32") == 0));
                const bool elemIsString = (ename && std::strcmp(ename, "std::string") == 0);
                const bool elemIsStruct = (elementType->getFieldCount() > 0);
                const bool isFixedSize  = containerType->isFixedSize();

                if (!elemIsInt && !elemIsFloat && !elemIsString && !elemIsStruct) {
                    // Still unsupported — bool / double / nested-container
                    // elements. R4.1b keeps the warn+nullptr policy for
                    // these and the std::array<std::string, N> case below.
                    ayt::log::warn("ayt_reflect_call_method: container element type '%s' not yet supported in R4.1b",
                                   ename ? ename : "(null)");
                    lua_pushnil(L);
                    return 1;
                } else if (isFixedSize && (elemIsInt || elemIsFloat)) {
                    // R4.1: std::array<T, N> of primitive — unchanged path.
                    const size_t elemSize = elemIsInt ? sizeof(int32_t) : sizeof(float);
                    size_t cap = containerType->getContainerSize(nullptr);
                    if (cap == 0) cap = 1;  // defensive (ArrayTypeInfo asserts N>0)
                    size_t N = (luaLen < cap) ? luaLen : cap;
                    void* mem = ::operator new(cap * elemSize);
                    std::memset(mem, 0, cap * elemSize);
                    for (size_t k = 0; k < N; ++k) {
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        if (elemIsInt) {
                            int32_t v = static_cast<int32_t>(lua_tointeger(L, -1));
                            std::memcpy(static_cast<uint8_t*>(mem) + k * elemSize, &v, elemSize);
                        } else {
                            float v = static_cast<float>(lua_tonumber(L, -1));
                            std::memcpy(static_cast<uint8_t*>(mem) + k * elemSize, &v, elemSize);
                        }
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = mem;
                    registerCleanup(mem, [](void* p) { ::operator delete(p); });
                } else if (isFixedSize && elemIsStruct) {
                    // R4.1d: std::array<MyStruct, N> — typed alloc via
                    // containerType->create() (delegates to
                    // ArrayTypeInfo<T, N>::create() = `new std::array<T, N>()`).
                    // Replaces R4.1b's raw-byte + ::operator delete path
                    // which leaked element dtors for non-trivially-
                    // destructible T (memset left bytes uninitialized;
                    // ::operator delete called no dtors).
                    //
                    // ArrayTypeInfo<T,N>::create() default-constructs N
                    // MyStruct objects (each T{} runs T's default ctor).
                    // Slots are valid MyStructs ready for field-by-field
                    // write. Cleanup runs containerType->destroy() =
                    // `delete array<T,N>` which calls each element's dtor.
                    //
                    // Restriction (orthogonal, pre-existing): MyStruct's
                    // fields must be reflect-supported primitives (same as
                    // the vector branch above and R3 struct-arg at L745-770).
                    size_t cap = containerType->getContainerSize(nullptr);
                    if (cap == 0) cap = 1;
                    size_t N = (luaLen < cap) ? luaLen : cap;
                    size_t fieldCount = elementType->getFieldCount();
                    void* typedArr = containerType->create();  // new std::array<MyStruct, N>()
                    for (size_t k = 0; k < N; ++k) {
                        void* elemSlot = containerType->getElementAt(typedArr, k);
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        if (lua_istable(L, -1)) {
                            for (size_t fi = 0; fi < fieldCount; ++fi) {
                                auto* field = elementType->getField(fi);
                                if (!field) continue;
                                lua_getfield(L, -1, field->getName());
                                if (!lua_isnil(L, -1)) {
                                    void* fieldPtr = field->get(elemSlot);
                                    storeFieldPrimitive(L, field, fieldPtr, -1);
                                }
                                lua_pop(L, 1);
                            }
                        }
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = typedArr;
                    auto* ct = containerType;  // capture for typed destroy
                    registerCleanup(typedArr, [ct](void* p) {
                        ct->destroy(p);  // delete std::array<T, N>() — runs ~T() on each
                    });
                } else if (!isFixedSize && elemIsInt) {
                    // R4.1: std::vector<int> — unchanged.
                    auto* vec = new std::vector<int>();
                    vec->reserve(luaLen);
                    for (size_t k = 0; k < luaLen; ++k) {
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        int32_t v = static_cast<int32_t>(lua_tointeger(L, -1));
                        vec->push_back(v);
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = vec;
                    registerCleanup(vec, [](void* p) { delete static_cast<std::vector<int>*>(p); });
                } else if (!isFixedSize && elemIsFloat) {
                    // R4.1: std::vector<float> — unchanged.
                    auto* vec = new std::vector<float>();
                    vec->reserve(luaLen);
                    for (size_t k = 0; k < luaLen; ++k) {
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        vec->push_back(static_cast<float>(lua_tonumber(L, -1)));
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = vec;
                    registerCleanup(vec, [](void* p) { delete static_cast<std::vector<float>*>(p); });
                } else if (!isFixedSize && elemIsString) {
                    // R4.1b: std::vector<std::string> — push_back each
                    // lua_tostring value. ~vector<std::string> destroys
                    // each element on delete (R3 std::string input pattern).
                    auto* vec = new std::vector<std::string>();
                    vec->reserve(luaLen);
                    for (size_t k = 0; k < luaLen; ++k) {
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        const char* s = lua_tostring(L, -1);
                        vec->emplace_back(s ? s : "");
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = vec;
                    registerCleanup(vec, [](void* p) {
                        delete static_cast<std::vector<std::string>*>(p);
                    });
                } else if (!isFixedSize && elemIsStruct) {
                    // R4.1d: std::vector<MyStruct> — typed alloc via
                    // containerType->create() (delegates to
                    // VectorTypeInfo<T>::create() = `new std::vector<T>()`).
                    // Replaces R4.1b's vector<uint8_t> reinterpret path
                    // which was UB for non-trivially-destructible T
                    // (vector<MyStruct>'s copy ctor would walk raw bytes
                    // from a vector<uint8_t> buffer).
                    //
                    // Element-fill: containerType->resize(typedVec, luaLen)
                    // default-constructs luaLen MyStruct objects (calls each
                    // T's default ctor). containerType->getElementAt(k)
                    // returns a valid MyStruct*; we write each field via
                    // storeFieldPrimitive at field offsets. Cleanup runs
                    // containerType->destroy() = `delete vector<T>` which
                    // calls each element's dtor.
                    //
                    // Restriction (orthogonal, pre-existing — same as R3
                    // struct-arg path at L745-770): MyStruct's fields must
                    // be reflect-supported primitives; struct fields with
                    // std::string sub-fields fail closed in
                    // storeFieldPrimitive and keep their default-constructed
                    // values.
                    size_t fieldCount = elementType->getFieldCount();
                    void* typedVec = containerType->create();  // new std::vector<MyStruct>()
                    containerType->resize(typedVec, luaLen);
                    for (size_t k = 0; k < luaLen; ++k) {
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        void* elemSlot = containerType->getElementAt(typedVec, k);
                        if (lua_istable(L, -1)) {
                            for (size_t fi = 0; fi < fieldCount; ++fi) {
                                auto* field = elementType->getField(fi);
                                if (!field) continue;
                                lua_getfield(L, -1, field->getName());
                                if (!lua_isnil(L, -1)) {
                                    void* fieldPtr = field->get(elemSlot);
                                    storeFieldPrimitive(L, field, fieldPtr, -1);
                                }
                                lua_pop(L, 1);
                            }
                        }
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = typedVec;
                    auto* ct = containerType;  // capture for typed destroy
                    registerCleanup(typedVec, [ct](void* p) {
                        ct->destroy(p);  // delete vector<MyStruct>() — runs ~T() on each
                    });
                } else if (isFixedSize && elemIsString) {
                    // R4.1c: std::array<std::string, N> — placement-new N
                    // strings on a heap block, fill from Lua via
                    // lua_tostring, explicit per-element ~std::string()
                    // walk on cleanup. (R4.1b deferred this branch — only
                    // std::array<std::string,N> arg remained; return-side
                    // is already covered by R4.1b's elemIsString return
                    // path since ArrayTypeInfo::getElementAt hands back
                    // std::string* for any in-bounds k.)
                    size_t cap = containerType->getContainerSize(nullptr);
                    if (cap == 0) cap = 1;  // defensive (ArrayTypeInfo asserts N>0)
                    size_t N = (luaLen < cap) ? luaLen : cap;
                    void* mem = ::operator new(cap * sizeof(std::string));
                    // Default-construct ALL cap slots (unused slots get empty
                    // strings — matches array<int,N>'s zero-fill convention
                    // for slots [luaLen..cap)).
                    for (size_t k = 0; k < cap; ++k) {
                        new (static_cast<std::string*>(mem) + k) std::string();
                    }
                    for (size_t k = 0; k < N; ++k) {
                        lua_rawgeti(L, stackIdx, static_cast<int>(k + 1));
                        const char* s = lua_tostring(L, -1);
                        *(static_cast<std::string*>(mem) + k) = std::string(s ? s : "");
                        lua_pop(L, 1);
                    }
                    argPtrs[i] = mem;
                    // HeapSlot stores a C-style function pointer, so the
                    // deleter is stateless w.r.t. cap — capture cap by
                    // value into the lambda body (mirrors R3 single-
                    // std::string cleanup at line 740).
                    registerCleanup(mem, [cap](void* p) {
                        for (size_t k = 0; k < cap; ++k) {
                            (static_cast<std::string*>(p) + k)->~basic_string();
                        }
                        ::operator delete(p);
                    });
                }
            }
        } else {
            // R4.2 (2026-07-13): out-param branch. Detected via
            // method->getParamIsOut(i) — true for non-const T& / T*
            // in the PMF signature. The bridge heap-allocates a
            // fresh T (default-initialised to zero bytes), seeds
            // it from the Lua arg if the user passed a value
            // (input + output idiom), and stores the pointer in
            // argPtrs[i]. After invoke, the post-invoke write-back
            // loop pushes the heap T back to Lua at the same
            // stack position so the Logia variable observes the
            // C++ write.
            //
            // Element-type scope: int / float (primitive) + struct
            // (any size with getFieldCount>0). std::string out-param
            // is deferred to R4.2b (placement-new in heap slot is
            // needed for non-trivially-copyable types — same
            // pattern as R3.0's std::string input path).
            if (method->getParamIsOut(i) && paramType) {
                const char* outTname = paramType->getName();
                const bool outIsInt    = (outTname && (std::strcmp(outTname, "int") == 0
                    || std::strcmp(outTname, "Int32") == 0 || std::strcmp(outTname, "int32_t") == 0));
                const bool outIsFloat  = (outTname && (std::strcmp(outTname, "float") == 0 || std::strcmp(outTname, "Float32") == 0));
                const bool outIsString = (outTname && std::strcmp(outTname, "std::string") == 0);
                const bool outIsStruct = paramType->getFieldCount() > 0;
                if (outIsInt) {
                    void* mem = ::operator new(sizeof(int32_t));
                    int32_t seed = static_cast<int32_t>(lua_tointeger(L, stackIdx));
                    std::memcpy(mem, &seed, sizeof(int32_t));
                    argPtrs[i] = mem;
                    registerCleanup(mem, [](void* p) { ::operator delete(p); });
                } else if (outIsFloat) {
                    void* mem = ::operator new(sizeof(float));
                    float seed = static_cast<float>(lua_tonumber(L, stackIdx));
                    std::memcpy(mem, &seed, sizeof(float));
                    argPtrs[i] = mem;
                    registerCleanup(mem, [](void* p) { ::operator delete(p); });
                } else if (outIsString) {
                    // R4.2b (2026-07-13): std::string& / std::string*
                    // out-param. Heap-allocate a std::string (fixed
                    // size regardless of SSO/heap state — same pattern
                    // R3.0 uses for the input path at L737-744, no
                    // placement-new needed). Seed from the Lua arg if
                    // the user passed a string (input + output idiom,
                    // mirroring the R4.2 struct out-param branch at
                    // L1042-1066); default-init to "" otherwise.
                    //
                    // The PMF gets a writable reference/pointer via
                    // readOutArg's std::string overloads (see
                    // AYScript/logia/AYScript/logia/AYScript/logia/AYScript/logia/MethodInfoImpl.h:303-329 / 589-615); both
                    // already work once the bridge stores a heap
                    // std::string* in argPtrs[i]. After invoke, the
                    // post-invoke write-back loop pushes the new
                    // contents via lua_pushlstring + lua_replace on
                    // the original arg slot (local Lua variable is
                    // not C-rebindable per the R4.2 self.* idiom).
                    auto* sp = new std::string();
                    if (lua_type(L, stackIdx) == LUA_TSTRING) {
                        const char* s = lua_tostring(L, stackIdx);
                        if (s) sp->assign(s);
                    }
                    argPtrs[i] = sp;
                    registerCleanup(sp, [](void* p) {
                        delete static_cast<std::string*>(p);
                    });
                } else if (outIsStruct) {
                    // Defensive fallback for a future type implementation
                    // that reports struct semantics outside the earlier
                    // getFieldCount branch. Preserve C++ object lifetime here
                    // as well.
                    void* mem = paramType->create();
                    if (!mem) {
                        ayt::log::error(
                            "ayt_reflect_call_method: %s.%s out parameter %zu type '%s' could not be constructed",
                            typeName.c_str(), methodName.c_str(), i,
                            outTname ? outTname : "(null)");
                        lua_pushnil(L);
                        return 1;
                    }
                    if (lua_istable(L, stackIdx)) {
                        size_t fieldCount = paramType->getFieldCount();
                        for (size_t fi = 0; fi < fieldCount; ++fi) {
                            auto* field = paramType->getField(fi);
                            if (!field) continue;
                            lua_getfield(L, stackIdx, field->getName());
                            if (!lua_isnil(L, -1)) {
                                void* fieldPtr = field->get(mem);
                                storeFieldPrimitive(L, field, fieldPtr, /*valueStackIdx=*/-1);
                            }
                            lua_pop(L, 1);
                        }
                    }
                    argPtrs[i] = mem;
                    auto* constructedType = paramType;
                    registerCleanup(mem, [constructedType](void* p) {
                        constructedType->destroy(p);
                    });
                } else {
                    // Truly unsupported out-param type (double, bool,
                    // container, unknown). Fall through to int (no
                    // write-back) — caller's PMF will see a default-
                    // initialised T*; user must not depend on write-back
                    // for these types until a future R4.x ships them.
                    ayt::log::warn("ayt_reflect_call_method: out-param type '%s' not yet supported",
                                   outTname ? outTname : "(null)");
                    lua_pushnil(L);
                    return 1;
                }
            } else {
                ayt::log::error(
                    "ayt_reflect_call_method: %s.%s parameter %zu type '%s' is unsupported",
                    typeName.c_str(), methodName.c_str(), i, tname);
                lua_pushnil(L);
                return 1;
            }
        }
    }

    const void* retPtr = method->invoke(selfPtr, argPtrs.data());

    // R4.2 (2026-07-13): post-invoke write-back. For each
    // out-param (non-const T& / T* in PMF signature), the bridge
    // already heap-allocated a fresh T (so the PMF has a valid
    // memory address to write to). After invoke, the C++ method
    // has typically written the result to a self.* field (the
    // standard Lua-side idiom for out-param: read self.foo after
    // the call), so the Logia source observes the new value
    // through `self`. For struct out-params, we also overwrite
    // the original arg slot with a fresh Lua table so that
    // patterns like `self.mutate(s); s.field = ...` see the
    // new state — but the local Lua variable binding is NOT
    // auto-rebound (Lua doesn't allow C-side rebinding of
    // locals); users must read self or pass a table by name
    // and re-fetch it.
    //
    // The cleanup queue (ScopeGuard below) still frees the
    // heap T after we read it for write-back, which is fine —
    // the Lua table is a copy.
    for (size_t i = 0; i < expected; ++i) {
        if (!method->getParamIsOut(i)) continue;
        auto* ptype = method->getParamType(i);
        if (!ptype) continue;
        const int stackIdx2 = static_cast<int>(i) + 4;
        const void* slotPtr = argPtrs[i];
        if (!slotPtr) continue;
        if (ptype->getFieldCount() > 0) {
            // R4.2 struct out-param write-back. Build a Lua table
            // with each field's new value via pushFieldPrimitive
            // (which recurses into nested structs for free).
            lua_newtable(L);
            const int newTblIdx = lua_gettop(L);
            size_t fieldCount = ptype->getFieldCount();
            for (size_t fi = 0; fi < fieldCount; ++fi) {
                auto* field = ptype->getField(fi);
                if (!field) continue;
                void* fieldPtr = const_cast<void*>(field->get(slotPtr));
                lua_pushstring(L, field->getName());
                pushFieldPrimitive(L, field, fieldPtr);
                lua_settable(L, newTblIdx);
            }
            // Replace the original arg slot with the post-invoke table.
            // Note: this only affects the *stack*; the user's local
            // Lua variable still points to the pre-invoke table.
            // The fixture uses self.* side effects to read back, so
            // this write-back is documentation/intent only for R4.2.
            lua_replace(L, stackIdx2);
        } else if (std::strcmp(ptype->getName(), "std::string") == 0) {
            // R4.2b (2026-07-13): std::string out-param write-back.
            // Push the heap std::string's contents onto the Lua
            // stack (lua_pushlstring copies, so the Lua string is
            // independent of the heap T's lifetime — the cleanup
            // queue frees the heap T after this loop). Then
            // lua_replace swaps the original arg slot to point at
            // the new Lua string. The user's local Lua variable
            // cannot be C-rebound (R4.2 lesson 22 — Lua semantics),
            // so the Logia source observes the new value via the
            // self.* side-effect idiom, same as struct out-param.
            const std::string* sp = static_cast<const std::string*>(slotPtr);
            lua_pushlstring(L, sp->data(), sp->size());
            lua_replace(L, stackIdx2);
        }
        // primitive out-params (int/float) intentionally fall through
        // — no Lua-side write-back is needed; the C++ method writes
        // the result to a self.* field that the script reads back.
    }

    auto* retType = method->getReturnType();
    if (retPtr == nullptr) {
        // void method (or a method that genuinely returned nothing)
        return 0;
    }
    if (retType == nullptr) {
        ayt::log::error(
            "ayt_reflect_call_method: %s.%s returned an unregistered type",
            typeName.c_str(), methodName.c_str());
        lua_pushnil(L);
        return 1;
    }

    // Push the return value. retPtr points into MethodInfoImpl's typed
    // thread-local return slot and remains valid until the next return of
    // the same C++ type on this thread.
    const char* tname = retType->getName();
    if (std::strcmp(tname, "int") == 0 || std::strcmp(tname, "Int32") == 0
        || std::strcmp(tname, "int32_t") == 0) {
        int32_t v = 0; std::memcpy(&v, retPtr, sizeof(int32_t));
        lua_pushinteger(L, static_cast<lua_Integer>(v));
    } else if (std::strcmp(tname, "float") == 0 || std::strcmp(tname, "Float32") == 0) {
        float v = 0.0f; std::memcpy(&v, retPtr, sizeof(float));
        lua_pushnumber(L, static_cast<lua_Number>(v));
    } else if (std::strcmp(tname, "bool") == 0 || std::strcmp(tname, "Bool") == 0) {
        bool v = false; std::memcpy(&v, retPtr, sizeof(bool));
        lua_pushboolean(L, v);
    } else if (std::strcmp(tname, "double") == 0 || std::strcmp(tname, "Float64") == 0) {
        double v = 0.0; std::memcpy(&v, retPtr, sizeof(double));
        lua_pushnumber(L, static_cast<lua_Number>(v));
    } else if (std::strcmp(tname, "Int64") == 0) {
        int64_t v = 0; std::memcpy(&v, retPtr, sizeof(int64_t));
        lua_pushinteger(L, static_cast<lua_Integer>(v));
    } else if (std::strcmp(tname, "std::string") == 0) {
        const std::string* sp = static_cast<const std::string*>(retPtr);
        lua_pushlstring(L, sp->data(), sp->size());
    } else if (dynamic_cast<ayt::reflect::IEnumTypeInfo*>(retType)) {
        // R3.5: registered enum return — typed path. MethodInfoImpl
        // storeReturn memcpy'd sizeof(E) into the TLS buffer; push
        // as Lua integer (same wire as the R3.0 nullptr fallback).
        int64_t v = 0;
        size_t sz = retType->getSize();
        if (sz > sizeof(v)) sz = sizeof(v);
        std::memcpy(&v, retPtr, sz);
        lua_pushinteger(L, static_cast<lua_Integer>(v));
    } else if (auto* containerType = dynamic_cast<ayt::reflect::IContainerTypeInfo*>(retType)) {
        // R4.1b (2026-07-13): container return (std::vector<T> or
        // std::array<T, N>). Walk getElementAt(i) and push each element
        // to a new Lua table. Element-type scope is {int, float,
        // std::string, struct}. The struct branch builds a Lua
        // sub-table per element via pushFieldPrimitive (recurses into
        // nested struct fields for free). 1-indexed layout matches
        // the R4.1 positional TableExpr emit shape — Logia reads via
        // getVec()[k] (Lua 1-indexed).
        auto* elementType = containerType->getElementType();
        const size_t N = containerType->getContainerSize(retPtr);
        lua_newtable(L);
        const int outerIdx = lua_gettop(L);

        if (!elementType || N == 0) {
            // Empty table — caller observes #t == 0.
        } else {
            const char* ename = elementType->getName();
            const bool elemIsInt    = (ename && (std::strcmp(ename, "int") == 0
                || std::strcmp(ename, "Int32") == 0 || std::strcmp(ename, "int32_t") == 0));
            const bool elemIsFloat  = (ename && (std::strcmp(ename, "float") == 0 || std::strcmp(ename, "Float32") == 0));
            const bool elemIsString = (ename && std::strcmp(ename, "std::string") == 0);
            const bool elemIsStruct = (elementType->getFieldCount() > 0);

            if (!elemIsInt && !elemIsFloat && !elemIsString && !elemIsStruct) {
                // bool / double / nested-container — push empty table,
                // caller observes #t == 0. Mirrors arg-marshal fail-closed.
                ayt::log::warn("ayt_reflect_call_method: container return element type '%s' not yet supported in R4.1b",
                               ename ? ename : "(null)");
            } else {
                for (size_t k = 0; k < N; ++k) {
                    const void* elemPtr = containerType->getElementAt(retPtr, k);
                    if (!elemPtr) {
                        // std::vector<bool> returns nullptr (bit-packed);
                        // push nil. R4.1b doesn't claim vector<bool>
                        // support anyway but this keeps the bridge from
                        // crashing on a mis-registered type.
                        lua_pushnil(L);
                    } else if (elemIsInt) {
                        int32_t v = 0;
                        std::memcpy(&v, elemPtr, sizeof(int32_t));
                        lua_pushinteger(L, static_cast<lua_Integer>(v));
                    } else if (elemIsFloat) {
                        float v = 0.0f;
                        std::memcpy(&v, elemPtr, sizeof(float));
                        lua_pushnumber(L, static_cast<lua_Number>(v));
                    } else if (elemIsString) {
                        const std::string* sp = static_cast<const std::string*>(elemPtr);
                        lua_pushlstring(L, sp->data(), sp->size());
                    } else {
                        // elemIsStruct — build a sub-table per element.
                        // Uses pushFieldPrimitive which already handles
                        // primitive leaves + nested-struct fields (R4.0).
                        // The sub-table is left on top of the Lua stack
                        // and the outer lua_rawseti assigns it at
                        // outerIdx[k+1] (which also pops the value).
                        lua_newtable(L);
                        const int subIdx = lua_gettop(L);
                        size_t fieldCount = elementType->getFieldCount();
                        for (size_t fi = 0; fi < fieldCount; ++fi) {
                            auto* field = elementType->getField(fi);
                            if (!field) continue;
                            void* fieldPtr = const_cast<void*>(field->get(elemPtr));
                            // pushFieldPrimitive pushes the value at
                            // fieldPtr; capture its top-of-stack slot for
                            // the lua_settable below.
                            if (pushFieldPrimitive(L, field, fieldPtr) == 1) {
                                lua_pushstring(L, field->getName());
                                lua_settable(L, subIdx);
                            } else {
                                // pushFieldPrimitive returned 0 — pop
                                // any leftover nil so the stack stays
                                // balanced.
                                if (lua_gettop(L) > subIdx) {
                                    lua_pop(L, 1);
                                }
                            }
                        }
                        // sub-table now at top of stack — fall through
                        // to lua_rawseti which assigns + pops it.
                    }
                    lua_rawseti(L, outerIdx, static_cast<int>(k + 1));
                }
            }
        }
    } else if (retType->getFieldCount() > 0) {
        // S3.12+R3: struct return. Build a Lua table and fill each
        // field via pushFieldPrimitive. Recursive for nested struct
        // fields (R4.0 extends R3: a field whose type is itself a
        // struct auto-builds a Lua sub-table).
        // The retPtr points to a TLS buffer holding a copy of the
        // struct by value; pushFieldPrimitive needs a non-const void*
        // (it does not mutate the bytes, but the signature requires
        // it). const_cast is safe here.
        lua_newtable(L);
        int outerIdx = lua_gettop(L);
        size_t fieldCount = retType->getFieldCount();
        for (size_t fi = 0; fi < fieldCount; ++fi) {
            auto* field = retType->getField(fi);
            if (!field) continue;
            void* fieldPtr = const_cast<void*>(field->get(retPtr));
            lua_pushstring(L, field->getName());
            pushFieldPrimitive(L, field, fieldPtr);
            lua_settable(L, outerIdx);
        }
    } else {
        ayt::log::error(
            "ayt_reflect_call_method: %s.%s return type '%s' is unsupported",
            typeName.c_str(), methodName.c_str(), tname ? tname : "(null)");
        lua_pushnil(L);
    }
    return 1;
}

// ------------------------------------------------------------
// Impl
// ------------------------------------------------------------

struct LogiaRuntimeBridge::Impl {
    static constexpr std::size_t kLuaMemoryLimitBytes = 64u * 1024u * 1024u;
    static constexpr int kLuaInstructionBudget = 1'000'000;

    struct LuaMemoryBudget {
        std::size_t used = 0;
        std::size_t peak = 0;
        bool instructionExhausted = false;
    } memoryBudget;

    static void* luaAllocator(void* userData, void* ptr,
                              std::size_t oldSize, std::size_t newSize)
    {
        auto* budget = static_cast<LuaMemoryBudget*>(userData);
        const std::size_t accountedOld = ptr ? oldSize : 0u;
        const std::size_t base = budget->used >= accountedOld
            ? budget->used - accountedOld
            : 0u;

        if (newSize == 0u) {
            std::free(ptr);
            budget->used = base;
            return nullptr;
        }
        if (newSize > kLuaMemoryLimitBytes - base) {
            return nullptr;
        }

        void* next = std::realloc(ptr, newSize);
        if (!next) return nullptr;
        budget->used = base + newSize;
        if (budget->used > budget->peak) budget->peak = budget->used;
        return next;
    }

    static void instructionBudgetHook(lua_State* L, lua_Debug*)
    {
        void* data=nullptr;lua_getallocf(L,&data);static_cast<LuaMemoryBudget*>(data)->instructionExhausted=true;
        luaL_error(L, "Logia execution instruction budget exceeded");
    }

    void resetExecutionBudget()
    {
        memoryBudget.instructionExhausted=false;
        lua_sethook(lua.lua_state(), &instructionBudgetHook,
                    LUA_MASKCOUNT, kLuaInstructionBudget);
    }

    // sol::state is non-copyable and non-movable; pimpl it.
    sol::state lua;
    ScriptDebugger debugger;
    ayt::entity::ActorScriptComponent* debugActor = nullptr;
    std::string debugScript;
    ScriptWorldFacade worldFacade;
    ScriptTasks tasks;
    ScriptProjectEvents projectEvents;
    struct HostEntry { logia::HostFunctionSignature signature; ScriptHostFunction function; };
    std::unordered_map<std::string, HostEntry> hostFunctions;

    // scriptName → module table (the table returned by the chunk)
    std::unordered_map<std::string, sol::table> scripts;
    std::unordered_map<void*, sol::table> actorSelf;
    std::unordered_map<void*, std::string> actorOwners;
    std::unordered_map<std::string, std::vector<std::string>> dependencies;
    LogiaRuntimeBridge* bridge = nullptr;
    std::string persistenceError;
    bool restoringState = false;
    std::pair<std::string, void*> persistentOwner() const {
        const auto owner=currentEventOwner();
        const auto marker=owner.rfind("/instance/");
        if(marker==std::string::npos) throw std::runtime_error("storage requires a receiver execution owner");
        return {owner.substr(0,marker),reinterpret_cast<void*>(static_cast<std::uintptr_t>(
            std::stoull(owner.substr(marker+10))))};
    }
    sol::object persistentSelf(void* receiver) {
        if(!receiver) throw std::runtime_error("persistence requires a receiver");
        const auto actor=actorSelf.find(receiver);
        return actor==actorSelf.end() ? sol::make_object(lua,receiver) : sol::make_object(lua,actor->second);
    }

    // S5 ED-03 (2026-07-15): per-script LogiaSourceMap indexed by
    // scriptName — paired with `scripts` so a `callLifecycle` Lua
    // panic can be translated back to the originating .logia line.
    // Cleared by `shutdown()` alongside `scripts` and the compile
    // cache. The map's `file` field is left empty by codegen (no
    // .logia path is known at compile time); the bridge caller can
    // populate it from its own context if it wants `getLastError`
    // to carry an absolute path.
    std::unordered_map<std::string, logia::LogiaSourceMap> sourceMaps;

    // EventBus outlives the Lua VM, so every subscription created by a
    // script must be disconnected before its sol::function is destroyed.
    std::vector<std::string> eventOwnerStack;
    std::unordered_map<ayt::event::ConnectionId, std::string> eventOwners;
    std::unordered_map<std::string,
        std::unordered_set<ayt::event::ConnectionId>> eventConnections;

    std::string currentEventOwner() const
    {
        return eventOwnerStack.empty() ? std::string{} : eventOwnerStack.back();
    }

    void enterEventOwner(const std::string& owner)
    {
        if (eventOwnerStack.empty()) for (const auto& [receiver, name] : actorOwners) if (name == owner) {
            auto self = actorSelf.find(receiver);
            if (self != actorSelf.end()) refreshActorSelf(lua,self->second,*static_cast<ayt::entity::ActorScriptComponent*>(receiver));
        }
        eventOwnerStack.push_back(owner);
    }

    void leaveEventOwner() noexcept
    {
        if (eventOwnerStack.empty()) return;
        auto owner = std::move(eventOwnerStack.back());eventOwnerStack.pop_back();
        if (!eventOwnerStack.empty() && eventOwnerStack.back() == owner) return;
        try { for (const auto& [receiver, name] : actorOwners) if (name == owner) {
            auto self = actorSelf.find(receiver);
            if (self != actorSelf.end()) commitActorSelf(self->second,*static_cast<ayt::entity::ActorScriptComponent*>(receiver));
        } } catch (const std::exception& error) { ayt::log::error("Logia Actor synchronization failed: %s",error.what()); }
    }

    void trackEventConnection(const std::string& owner,
                              ayt::event::ConnectionId id)
    {
        if (id == ayt::event::kInvalidConnectionId) return;
        eventOwners[id] = owner;
        eventConnections[owner].insert(id);
    }

    void forgetEventConnection(ayt::event::ConnectionId id)
    {
        auto ownerIt = eventOwners.find(id);
        if (ownerIt == eventOwners.end()) return;
        auto connectionsIt = eventConnections.find(ownerIt->second);
        if (connectionsIt != eventConnections.end()) {
            connectionsIt->second.erase(id);
            if (connectionsIt->second.empty()) eventConnections.erase(connectionsIt);
        }
        eventOwners.erase(ownerIt);
    }

    void unsubscribeEventConnections(const std::string& owner)
    {
        std::vector<ayt::event::ConnectionId> ids;
        for (auto it = eventConnections.begin(); it != eventConnections.end();) {
            if (it->first == owner || it->first.starts_with(owner + "/instance/")) {
                ids.insert(ids.end(), it->second.begin(), it->second.end());
                it = eventConnections.erase(it);
            } else ++it;
        }
        auto& bus = ayt::event::EventBus::instance();
        for (auto id : ids) {
            eventOwners.erase(id);
            bus.unsubscribe(id);
        }
    }

    void unsubscribeAllEventConnections()
    {
        std::vector<ayt::event::ConnectionId> ids;
        ids.reserve(eventOwners.size());
        for (const auto& entry : eventOwners) ids.push_back(entry.first);
        eventOwners.clear();
        eventConnections.clear();
        eventOwnerStack.clear();
        auto& bus = ayt::event::EventBus::instance();
        for (auto id : ids) bus.unsubscribe(id);
    }

    // S5 ED-03 (2026-07-15): last Lua runtime error captured by
    // `callLifecycle` (and by chunk-load errors in `loadScript`).
    // Read via `LogiaRuntimeBridge::getLastError()`. Cleared by
    // `shutdown()` and reset on every successful lifecycle call.
    LogiaRuntimeBridge::TranslatedRuntimeError _lastError;

    // S3.5: ambient time/input state, owned by the bridge.
    // Populated by tickAmbient() before any lifecycle dispatch;
    // read by `time.delta` / `time.total` Lua accessors. The
    // ScriptSubSystem is the only legitimate writer — tests can
    // poke the values directly through the public setters.
    float _currentDelta  = 0.0f;
    float _totalElapsed  = 0.0f;

    // S3.5: injectable input backend. Default points at the
    // file-local MockInputProvider defined in the anon namespace
    // above. setInputProvider() swaps it out; lifetime is the
    // caller's (test or production host).
    LogiaRuntimeBridge::InputProvider* _input = &g_defaultInputProvider;

    // S3.6 (LG-06a): in-memory compile cache. Keyed by
    // (source-hash, LogiaHostContext fields, pipeline-version).
    // Value holds the generated Lua source (empty when compile
    // failed) and a snapshot of the diagnostics surface — so a
    // cache hit on a previously-failing source reproduces the same
    // error report without re-running the front end.
    //
    // S5 ED-03 (2026-07-15): also caches the per-line Lua →
    // Logia source map so a cache-hit path can re-install the
    // source map alongside the regenerated Lua chunk without
    // re-running the front end.
    struct CompileCacheEntry {
        std::string generatedLua;
        logia::LogiaSourceMap sourceMap;  // S5 ED-03
        std::vector<logia::CompilerError> diagnostics;
        bool compileOk = false;  // captures success/failure once.
    };
    std::unordered_map<CompileCacheKey, CompileCacheEntry,
                       CompileCacheKeyHash> _compileCache;

    // S3.6: hit/miss counters exposed via the public API.
    // _hits counts loadScript calls that found a matching entry and
    // skipped Lex/Parser/Semantic/Codegen entirely (still re-ran
    // the cached Lua chunk via safe_script + module-table caching).
    std::size_t _compileHits  = 0;
    std::size_t _compileMisses = 0;

    bool initialized = false;
    // False after shutdown(); the existing sol::state is left in place
    // until ~Impl or ensureLua() on the next loadScript/initialize.
    // Avoids eager sol::state{} replacement on shutdown's stack frame.
    bool _luaLive = false;
    const std::thread::id ownerThread = std::this_thread::get_id();

    bool isOwnerThread() const noexcept
    {
        return std::this_thread::get_id() == ownerThread;
    }

    bool requireOwnerThread(const char* operation) const noexcept
    {
        if (isOwnerThread()) return true;
        ayt::log::error(
            "LogiaRuntimeBridge::%s rejected: call must run on the runtime owner thread",
            operation ? operation : "(unknown)");
        return false;
    }

    Impl()
    {
        ensureLua();
        initialized = true;
    }

    void ensureLua()
    {
        if (_luaLive) {
            return;
        }
        lua = sol::state(&sol::default_at_panic, &luaAllocator, &memoryBudget);
        lua.open_libraries(
            sol::lib::base,
            sol::lib::string,
            sol::lib::table,
            sol::lib::math,
            sol::lib::utf8);
        // Logia scripts are data-driven engine code, not general-purpose Lua
        // loaders. Remove base-library escape hatches and protected-call
        // wrappers so an instruction-budget error cannot be swallowed in an
        // endless pcall loop.
        lua["dofile"] = sol::nil;
        lua["loadfile"] = sol::nil;
        lua["load"] = sol::nil;
        lua["pcall"] = sol::nil;
        lua["xpcall"] = sol::nil;
        resetExecutionBudget();
        // S3.10: register int/float/bool/... so any host (Component,
        // System, Tool) emitting ayt_reflect_*_field calls finds
        // a non-null ITypeInfo for the field. Idempotent across
        // multiple ensureLua() invocations (findType guard inside).
        ensureBuiltinTypesRegistered();
        registerEngineApi();
        _luaLive = true;
    }

    void registerEngineApi()
    {
        worldFacade.install(lua);
        sol::table entityFunctions = lua["entity"];
        entityFunctions["self"] = [this]() -> std::int64_t {
            if (eventOwnerStack.empty()) return 0;
            for (const auto& [actor,owner] : actorOwners)
                if (owner == eventOwnerStack.back())
                    return worldFacade.expose(static_cast<ayt::entity::ActorScriptComponent*>(actor)->getEntity());
            return 0;
        };
        // log table → wraps AYLog
        auto logTbl = lua.create_table();
        logTbl["info"]  = [](const std::string& s) {
            ayt::log::info("%s", s.c_str());
        };
        logTbl["warn"]  = [](const std::string& s) {
            ayt::log::warn("%s", s.c_str());
        };
        logTbl["error"] = [](const std::string& s) {
            ayt::log::error("%s", s.c_str());
        };
        lua["log"] = logTbl;

        // S3.5: time table — `delta` / `total` are functions so Lua
        // can call `time.delta()` (codegen lowers Logia `time.delta`).
        // Lambdas read live Impl scalars updated by tickAmbient().
        // S3.5: time table — `delta` and `total` are kept in sync
        // with the bridge's _currentDelta / _totalElapsed scalars
        // via tickAmbient(). The bare-Lua emission in AYLuaCodegen
        // (`time.delta` / `time.total`) reads them as plain numbers;
        // tickAmbient pushes fresh values after each dispatcher tick.
        auto timeTbl = lua.create_table();
        timeTbl["delta"] = 0.0;
        timeTbl["total"] = 0.0;
        lua["time"] = timeTbl;

        // S3.5: input table defers to the injectable provider.
        // Lambdas capture `this` so swapping providers takes
        // effect immediately for subsequent lifecycle calls (no
        // need to rebuild the table). Tests assert this in
        // Test_LogiaAmbient.cpp.
        auto inputTbl = lua.create_table();
        inputTbl["is_pressed"] = [this](const std::string& k) -> bool {
            auto* p = _input ? _input : &g_defaultInputProvider;
            return p->isPressed(k);
        };
        inputTbl["is_just_pressed"] = [this](const std::string& k) -> bool {
            auto* p = _input ? _input : &g_defaultInputProvider;
            return p->isJustPressed(k);
        };
        // INT-03 (2026-07-15): axis (float) + is_just_released
        // (bool edge). Same provider-dispatch shape as the bool
        // siblings — pure lambda forwarding to the registered
        // InputProvider (or default mock fallback). Real AYDevice
        // wiring: DeviceInputProvider overrides both. The semantic
        // analyzer's `isStaticallyNumeric` sibling recognizes
        // input.axis(...) so `if axis() > 0.1 && is_just_pressed(...)`
        // type-checks cleanly.
        inputTbl["is_just_released"] = [this](const std::string& k) -> bool {
            auto* p = _input ? _input : &g_defaultInputProvider;
            return p->isJustReleased(k);
        };
        inputTbl["axis"] = [this](const std::string& k) -> float {
            auto* p = _input ? _input : &g_defaultInputProvider;
            return p->getAxisValue(k);
        };
        // M1 (2026-07-15): 2-axis read returns a fresh Lua table
        // {x=, y=}. Provider's getAxisValue2D (new INT-03-style
        // virtual) signals bound vs unbound via return value;
        // unbound → caller sees {0, 0} since the lambda-init defaults
        // x/y = 0.0. Documented convention: zero-vector means
        // "no 2-axis binding for this name" so vec2.length returns 0
        // safely and vec2.normalized passthroughs the zero vector.
        inputTbl["vec2"] = [this](const std::string& k) -> sol::table {
            auto* p = _input ? _input : &g_defaultInputProvider;
            double x = 0.0;
            double y = 0.0;
            // Unbound: ignore the false return; x/y stay 0.0.
            (void)p->getAxisValue2D(k, x, y);
            sol::table t = lua.create_table();
            t["x"] = x;
            t["y"] = y;
            return t;
        };
        lua["input"] = inputTbl;

        // M1 (2026-07-15): vec2 helpers operate on Lua tables
        // {x=number, y=number}. Pure data — operations live in the
        // ambient, mirrors the input/time/log table pattern (no
        // metatable, no usertype). Accept both keyed and array-style
        // tables; missing/non-numeric fields fall back to safe
        // defaults (length → 0.0, normalized → passthrough input).
        // `vec2.normalized` mutates the input table to avoid an
        // extra allocation — see design.md for the trade-off
        // discussion; future slice can flip to a fresh table if pure
        // semantics become required.
        auto vec2Tbl = lua.create_table();
        // M1 (2026-07-15): vec2 helpers read inputs via a small
        // pair-extract helper that accepts both keyed `{x=, y=}`
        // (FVector2-shape) and array-style `{number, number}` (1-indexed
        // positional — common Logia literal pattern: `{3, 4}`). For
        // any other shape (nil, empty, mixed-type fields) we yield
        // {0.0, false} so callers see safe defaults and `length` returns
        // 0 while `normalized` passthroughs the input unchanged.
        auto readVec2 = [](sol::table v, double& outX, double& outY) -> bool {
            sol::optional<double> xk = v["x"];
            sol::optional<double> yk = v["y"];
            if (xk && yk) { outX = *xk; outY = *yk; return true; }
            sol::optional<double> xa = v[1];
            sol::optional<double> ya = v[2];
            if (xa && ya) { outX = *xa; outY = *ya; return true; }
            outX = 0.0;
            outY = 0.0;
            return false;
        };
        vec2Tbl["length"] = [readVec2](sol::table v) -> double {
            double x = 0.0, y = 0.0;
            if (!readVec2(v, x, y)) return 0.0;
            return std::sqrt(x * x + y * y);
        };
        vec2Tbl["normalized"] = [readVec2](sol::table v) -> sol::table {
            double x = 0.0, y = 0.0;
            if (!readVec2(v, x, y)) return v;
            double len = std::sqrt(x * x + y * y);
            if (len == 0.0) return v;  // zero-vector passthrough
            v["x"] = x / len;
            v["y"] = y / len;
            return v;
        };
        lua["vec2"] = vec2Tbl;
        registerScriptMathAndArrays(lua);
        auto storage=lua.create_table();
        storage["snapshot"]=[this]() {
            auto [name,receiver]=persistentOwner();
            auto result=bridge->snapshotPersistentState(name,receiver);
            persistenceError=result.error; return result.json;
        };
        storage["restore"]=[this](const std::string& json) {
            auto [name,receiver]=persistentOwner();
            auto result=bridge->restorePersistentState(name,receiver,json);
            persistenceError=result.error; return result.success;
        };
        storage["version"]=[this]() -> lua_Integer {
            auto [name,receiver]=persistentOwner(); (void)receiver;
            return scripts.at(name).get<lua_Integer>("_persistenceVersion");
        };
        storage["error"]=[this]() { return persistenceError; };
        lua["storage"]=storage;

        // INT-04: ambient event.emit / subscribe / unsubscribe →
        // EventBus string aliases. Does NOT route S4.1 signal/emit/
        // connect through the bus (design §14.5.1). EventHandler host
        // (INT-04b) uses the same ambient surface via loadEventHandler.
        // deferred to INT-04b.
        LogiaEventHooks eventHooks;
        eventHooks.isRuntimeThread = [this] { return isOwnerThread(); };
        eventHooks.resetExecutionBudget = [this] { if(eventOwnerStack.empty())resetExecutionBudget(); };
        eventHooks.executionBudgetExhausted=[this]{return memoryBudget.instructionExhausted;};
        eventHooks.currentOwner = [this] { return currentEventOwner(); };
        eventHooks.onSubscribed = [this](const std::string& owner,
                                         ayt::event::ConnectionId id) {
            trackEventConnection(owner, id);
        };
        eventHooks.onUnsubscribed = [this](ayt::event::ConnectionId id) {
            forgetEventConnection(id);
        };
        eventHooks.enterOwner = [this](const std::string& owner) {
            enterEventOwner(owner);
        };
        eventHooks.leaveOwner = [this] { leaveEventOwner(); };
        installLogiaEventAmbient(lua, ayt::event::EventBus::instance(),eventHooks);
        projectEvents.install(lua,std::move(eventHooks));
        tasks.install(lua, ScriptTaskHooks{
            [this] { return currentEventOwner(); },
            [this](const std::string& owner) { enterEventOwner(owner); },
            [this] { leaveEventOwner(); }});

        // LG-05 / S3.3: AYReflect-backed self.field read/write.
        // Registered as plain lua_CFunction entries (raw
        // lua_register) so generated Logia can call them as
        // `ayt_reflect_get_field(self, "Type", "field")`. The first
        // arg is the receiver lightuserdata (= the
        // ScriptComponent* pass-through from callLifecycle), the
        // next two args are string type/field names resolved
        // against AYReflect's TypeRegistry at runtime.
        lua_register(lua, "ayt_reflect_get_field", &ayt_reflect_get_field_c);
        lua_register(lua, "ayt_reflect_set_field", &ayt_reflect_set_field_c);
        // S3.11: multi-hop struct chain reflect (LG-05 extension).
        // Chain is baked into Lua args; the bridge walks offset
        // arithmetic via repeated field->get() and re-derives each
        // intermediate type name from the field's ITypeInfo name.
        lua_register(lua, "ayt_reflect_get_field_chain",
                     &ayt_reflect_get_field_chain_c);
        lua_register(lua, "ayt_reflect_set_field_chain",
                     &ayt_reflect_set_field_chain_c);
        // S3.12 (track R2 §5.7.4): method-call reflect path. Stack
        // signature (self, typeName, methodName, args...). Returns
        // 0 for void methods or 1 with the return value pushed.
        lua_register(lua, "ayt_reflect_call_method",
                     &ayt_reflect_call_method_c);

        // Test-only witness: scripts can assign a string here to make
        // observable side effects for unit tests. Production code
        // never touches this; it exists solely so the LogiaAdapter
        // tests can verify that a lifecycle method actually ran and
        // that the receiver/self mapping is correct without parsing
        // AYLog output.
        lua["__test_witness"] = std::string{};

        // Numeric witness slots used by ambient.time inspectors in
        // Test_LogiaAmbient.cpp. Pre-registering them with explicit
        // numeric types lets scripts assign `__witness_delta =
        // time.delta` (a Lua number) without sol2 auto-typing the
        // global to nil on first touch. tryGetLuaGlobalNumber reads
        // these back via lua["__witness_delta"] and fails closed
        // (returns false) if the global is missing.
        lua["__witness_delta"] = 0.0;
        lua["__witness_total"] = 0.0;
    }
};

// ------------------------------------------------------------
// Public API
// ------------------------------------------------------------

LogiaRuntimeBridge::LogiaRuntimeBridge()
    : _impl(std::make_unique<Impl>()) { _impl->bridge=this; }

LogiaRuntimeBridge::~LogiaRuntimeBridge()
{
    if (_impl) shutdown();
}

bool LogiaRuntimeBridge::initialize()
{
    if (!_impl->requireOwnerThread("initialize")) return false;
    _impl->ensureLua();
    if (_impl->initialized) return true;
    _impl->initialized = true;
    return true;
}

void LogiaRuntimeBridge::shutdown()
{
    if (!_impl || !_impl->requireOwnerThread("shutdown") || _impl->debugger.executing()) return;
    stopDebug();
    _impl->tasks.clear();
    // EventBus is process-global and can otherwise retain protected Lua
    // functions after the VM has been reset or destroyed.
    _impl->unsubscribeAllEventConnections();
    _impl->projectEvents.clear();
    _impl->scripts.clear();
    _impl->actorSelf.clear();
    _impl->actorOwners.clear();
    _impl->dependencies.clear();
    _impl->hostFunctions.clear();
    _impl->worldFacade.bind(nullptr, {});
    // S5 ED-03 (2026-07-15): also clear the per-script source maps.
    // Paired with `scripts` so a post-shutdown loadScript starts
    // from a clean state — no stale Lua → Logia line translations
    // for scripts whose module tables are gone.
    _impl->sourceMaps.clear();
    // S5 ED-03 (2026-07-15): drop the last captured runtime error
    // so a fresh post-shutdown session starts with no error state.
    _impl->_lastError = LogiaRuntimeBridge::TranslatedRuntimeError{};
    // S3.6 (LG-06a): shutdown also wipes the compile cache so a
    // post-shutdown loadScript starts from a clean miss. _impl is
    // preserved across shutdown() (the bridge is reusable), but the
    // source-to-Lua map is bound to the previous pipeline run.
    _impl->_compileCache.clear();
    _impl->_compileHits   = 0;
    _impl->_compileMisses = 0;
    _impl->_currentDelta  = 0.0f;
    _impl->_totalElapsed  = 0.0f;
    _impl->initialized    = false;
    // Mark the VM inactive without constructing a replacement here.
    // ensureLua() recreates on the next loadScript/initialize path;
    // ~Impl destroys the existing sol::state once at process teardown.
    _impl->_luaLive = false;
}

bool LogiaRuntimeBridge::isInitialized() const
{
    return _impl && _impl->requireOwnerThread("isInitialized")
        ? _impl->initialized
        : false;
}

bool LogiaRuntimeBridge::loadScript(const std::string& scriptName,
                                    const std::string& logiaSource,
                                    std::vector<logia::CompilerError>& errors)
{
    // Default-ctx delegator (S2.5 / S3.5 / LG-03 preserved callers).
    // Existing tests rely on the no-ctx overload matching the S2.5
    // semantics — see Test_LogiaRuntime/Test_LogiaSemantic/
    // Test_LogiaAmbient for the full set that hits this path.
    return loadScript(scriptName, logiaSource,
                      logia::defaultLogiaHostContext(), errors);
}

// S3.6 (LG-06a): the real implementation. Keyed by
// (source, hostContext, kLogiaPipelineVersion). On hit, skip
// Lexer/Parser/Semantic/Codegen and re-execute the cached Lua
// chunk. On miss, run the full pipeline and cache the result.
bool LogiaRuntimeBridge::loadScript(const std::string& scriptName,
                                    const std::string& logiaSource,
                                    const logia::LogiaHostContext& requestedContext,
                                    std::vector<logia::CompilerError>& errors)
{
    if (!_impl->requireOwnerThread("loadScript")) {
        errors.clear();
        errors.emplace_back(logia::ErrorCode::InvalidOperation,
                            "loadScript must run on the Lua runtime owner thread",
                            0, 0);
        return false;
    }
    if (_impl->debugger.executing()) { errors.clear(); errors.emplace_back(logia::ErrorCode::InvalidOperation, "cannot load scripts inside debug execution",0,0); return false; }
    stopDebug();
    auto ctx = requestedContext;
    for (const auto& [name, entry] : _impl->hostFunctions) ctx.hostFunctions[name] = entry.signature;
    _impl->ensureLua();
    errors.clear();
    for(const auto& [name,types]:_impl->projectEvents.schemas) {
        auto old=ctx.projectEventSchemas.find(name);
        if(old!=ctx.projectEventSchemas.end() && old->second!=types) {
            errors.emplace_back(logia::ErrorCode::TypeMismatch,"project event context conflicts with live schema",0,0);return false;
        }
        ctx.projectEventSchemas[name]=types;
    }
    // Imported files are re-read on each load/reload. Never reuse a main-source
    // cache hit while an imported source may have changed independently.
    if (logiaSource.find("import") != std::string::npos) _impl->_compileCache.erase(makeCacheKey(logiaSource, ctx));

    // S3.6: cache lookup. The Lua-state piece (safe_script +
    // module-table registration) still runs every call because the
    // sol::state can be reset by shutdown() or affected by error
    // paths; caching only the *compile-side* output is correct and
    // matches the spec ("skips Lexer/Parser/Semantic/Codegen").
    const CompileCacheKey cacheKey = makeCacheKey(logiaSource, ctx);
    auto cacheIt = _impl->_compileCache.find(cacheKey);
    std::string cachedLua;
    logia::LogiaSourceMap cachedMap;  // S5 ED-03: cache-hit's source map.
    bool cachedOk = false;
    const bool isCacheHit = (cacheIt != _impl->_compileCache.end());

    if (isCacheHit) {
        ++_impl->_compileHits;
        cachedLua = cacheIt->second.generatedLua;
        cachedMap = cacheIt->second.sourceMap;
        errors = cacheIt->second.diagnostics;
        cachedOk  = cacheIt->second.compileOk;
    } else {
        ++_impl->_compileMisses;
    }

    // Bridge stage 1: get a `luaSrc` + `luaOk` either from cache
    // (cache hit) or by running the full pipeline (cache miss).
    std::string luaSrc;
    logia::LogiaSourceMap sourceMap;  // S5 ED-03: alongside luaSrc.
    bool luaOk  = false;
    if (isCacheHit) {
        luaSrc = cachedLua;
        sourceMap = cachedMap;  // S5 ED-03
        luaOk  = cachedOk;
        if (!luaOk) {
            // A failed compile is a cacheable result too. Replay the exact
            // diagnostics so editor output is identical on hit and miss.
            _impl->scripts.erase(scriptName);
            // S5 ED-03: drop the cached source map too so
            // `hasScript` and `sourceMaps` stay in sync (the
            // failed compile has no Lua chunk to translate
            // against).
            _impl->sourceMaps.erase(scriptName);
            return false;
        }
    } else {
        // Cache miss — run the full pipeline (heap-backed; see
        // compileLogiaToLua in AYScript/logia/AYScript/logia/AYScript/logia/AYScript/logia/LogiaPipeline.h).
        logia::LuaCodegenOptions opts;
        opts.scriptName = scriptName;
        logia::LogiaToLuaResult pipeline =
            logia::compileLogiaToLua(logiaSource, ctx, opts);
        if (!pipeline.success) {
            errors = pipeline.errors;
            _impl->scripts.erase(scriptName);
            _impl->sourceMaps.erase(scriptName);  // S5 ED-03
            _impl->_compileCache[cacheKey] = Impl::CompileCacheEntry{
                std::string{},
                logia::LogiaSourceMap{},  // S5 ED-03: default-constructed.
                errors,
                false,
            };
            return false;
        }

        luaSrc = std::move(pipeline.lua);
        _impl->dependencies[scriptName] = pipeline.dependencies;
        sourceMap = std::move(pipeline.sourceMap);  // S5 ED-03
        luaOk  = true;

        // Populate the cache BEFORE running the Lua chunk so a
        // successful safe_script that then produces a runtime error
        // still leaves the compile result cached for the next load.
        // S5 ED-03 (2026-07-15): also cache the source map.
        _impl->_compileCache[cacheKey] = Impl::CompileCacheEntry{
            luaSrc,
            sourceMap,
            {},
            true,
        };
    }

    // 3. Execute the Lua chunk in sol::state (runs on every call —
    //    safe_script rebinds the chunk into the live sol::state).
    _impl->resetExecutionBudget();
    auto result = _impl->lua.safe_script(luaSrc, sol::script_pass_on_error, "logia:" + scriptName);
    if (!result.valid()) {
        sol::error err = result;
        logia::CompilerError ce;
        ce.code = logia::ErrorCode::InvalidOperation;
        ce.message = std::string("Lua load failed: ") + err.what();
        ce.line = 0;
        ce.column = 0;
        errors.push_back(std::move(ce));
        _impl->scripts.erase(scriptName);
        // S5 ED-03 (2026-07-15): a chunk-load error means the Lua
        // chunk didn't execute to completion — there's no
        // runnable module table, so the source map is meaningless.
        // Drop it so `hasScript` and `sourceMaps` stay consistent.
        _impl->sourceMaps.erase(scriptName);
        return false;
    }

    // 4. The chunk returns the module table; cache it.
    sol::object returned = result;
    if (returned.get_type() != sol::type::table) {
        logia::CompilerError ce;
        ce.code = logia::ErrorCode::InvalidOperation;
        ce.message = "Logia chunk did not return a table";
        ce.line = 0;
        ce.column = 0;
        errors.push_back(std::move(ce));
        _impl->scripts.erase(scriptName);
        // S5 ED-03 (2026-07-15): same rationale as the safe_script
        // error path above — no module table, drop the source map.
        _impl->sourceMaps.erase(scriptName);
        return false;
    }
    sol::table module=returned.as<sol::table>();
    sol::object schemas=module["_projectEventSchemas"];
    const auto previousSchemas=_impl->projectEvents.schemas;
    if(schemas.is<sol::table>())for(const auto& entry:schemas.as<sol::table>()) {
        sol::table fields=entry.second.as<sol::table>();std::vector<std::string> types;
        for(size_t i=1;i<=fields.size();++i)types.push_back(fields.get<std::string>(i));
        if(!_impl->projectEvents.registerSchema(entry.first.as<std::string>(),types)) {
            _impl->projectEvents.schemas=previousSchemas;
            errors.emplace_back(logia::ErrorCode::TypeMismatch,_impl->projectEvents.error,0,0);
            _impl->scripts.erase(scriptName);_impl->sourceMaps.erase(scriptName);return false;
        }
    }
    _impl->scripts[scriptName] = returned;
    // S5 ED-03 (2026-07-15): store the source map alongside the
    // module table so `callLifecycle` can translate runtime
    // panics back to the originating Logia line. The source map
    // is identified by the same `scriptName` key as the module
    // table; both maps are erased in lockstep on every error
    // path that drops `scripts[name]`.
    _impl->sourceMaps[scriptName] = std::move(sourceMap);
    return true;
}

// ------------------------------------------------------------
// S3.7a (LG-06b part A) — in-memory reload
//
// Implementation strategy: delegate to loadScript (which already
// erases-then-rebinds the scriptName entry, runs the cache lookup
// keyed by (source, ctx, pipelineVersion), and is the single source
// of truth for the compile + load pipeline). The only S3.7a
// addition is the failure policy: on a compile miss, loadScript
// itself erases the cached module — which would drop a previously
// good script on a typo. We capture the prior good state, call
// loadScript, and if it fails, restore the prior module table.
//
// The captured `prior` sol::table is a value-type copy of the
// sol::state's reference to the original module table. sol2's
// sol::table is a cheap handle (a lua_State* + stack index), so
// capturing the prior state is just a copy of the handle and
// re-inserting it on failure preserves the live module binding.
// ------------------------------------------------------------

bool LogiaRuntimeBridge::reloadScript(const std::string& scriptName,
                                      const std::string& logiaSource,
                                      std::vector<logia::CompilerError>& errors)
{
    // Default-ctx delegator (mirrors the loadScript 3-arg form).
    return reloadScript(scriptName, logiaSource,
                        logia::defaultLogiaHostContext(), errors);
}

bool LogiaRuntimeBridge::reloadScript(const std::string& scriptName,
                                      const std::string& logiaSource,
                                      const logia::LogiaHostContext& ctx,
                                      std::vector<logia::CompilerError>& errors)
{
    if (!_impl->requireOwnerThread("reloadScript")) {
        errors.clear();
        errors.emplace_back(logia::ErrorCode::InvalidOperation,
                            "reloadScript must run on the Lua runtime owner thread",
                            0, 0);
        return false;
    }
    // S3.7a failure policy: snapshot the prior module so a failed
    // reload does not detach the previously-loaded script. A
    // successful loadScript will overwrite the map entry; a
    // failed loadScript will erase it — in which case we restore
    // the snapshot. hasScript(name) therefore stays true across
    // a failed reload.
    sol::table prior;
    bool hadPrior = false;
    auto priorIt = _impl->scripts.find(scriptName);
    if (priorIt != _impl->scripts.end()) {
        prior = priorIt->second;  // sol::table is a cheap handle copy
        hadPrior = true;
    }
    logia::LogiaSourceMap priorMap;
    bool hadPriorMap = false;
    auto priorMapIt = _impl->sourceMaps.find(scriptName);
    if (priorMapIt != _impl->sourceMaps.end()) {
        priorMap = priorMapIt->second;
        hadPriorMap = true;
    }

    auto priorDependencies = scriptDependencies(scriptName);
    const bool ok = loadScript(scriptName, logiaSource, ctx, errors);
    if (!ok && hadPrior) {
        // loadScript erased the entry on failure; restore the
        // prior good module so the running game keeps its binding.
        _impl->scripts[scriptName] = prior;
        if (hadPriorMap) _impl->sourceMaps[scriptName] = priorMap;
        _impl->dependencies[scriptName]=priorDependencies;
    }
    if (!ok) return false;
    if (hadPrior && ctx.strictSemantics && ctx.expectSelf) {
        sol::table next = _impl->scripts.at(scriptName);
        sol::object oldStates = prior["_instanceState"];
        sol::object oldSchema = prior["_stateSchema"];
        if (oldStates.is<sol::table>() && oldSchema.is<sol::table>()) {
            next["_previousState"] = oldStates;
            next["_previousSchema"] = oldSchema;
            sol::protected_function migrate = next["_get_state"];
            if (migrate.valid()) for (const auto& entry : oldStates.as<sol::table>()) {
                _impl->resetExecutionBudget();
                auto migrated = migrate(entry.first);
                if (!migrated.valid()) {
                    sol::error error = migrated;
                    errors.push_back({logia::ErrorCode::InvalidOperation, std::string("state migration failed: ")+error.what(),0,0});
                    _impl->scripts[scriptName]=prior;
                    if(hadPriorMap) _impl->sourceMaps[scriptName]=priorMap;
                    _impl->dependencies[scriptName]=priorDependencies;
                    return false;
                }
            }
        }
    }

    if (ctx.kind == logia::LogiaHostKind::EventHandler) {
        // Swap handler registrations only after the replacement module has
        // compiled and loaded. If its bind step fails, restore and rebind the
        // previous module so hot reload is transactional.
        _impl->unsubscribeEventConnections(scriptName);
        if (!callLifecycle(scriptName, "run", nullptr, nullptr)) {
            const auto bindError = getLastError();
            _impl->unsubscribeEventConnections(scriptName);
            if (hadPrior) {
                _impl->scripts[scriptName] = prior;
                if (hadPriorMap) _impl->sourceMaps[scriptName] = priorMap;
        _impl->dependencies[scriptName]=priorDependencies;
                (void)callLifecycle(scriptName, "run", nullptr, nullptr);
            } else {
                _impl->scripts.erase(scriptName);
                _impl->sourceMaps.erase(scriptName);
            }
            _impl->_lastError = bindError;
            errors.emplace_back(
                logia::ErrorCode::InvalidOperation,
                bindError.luaMessage.empty()
                    ? "Event handler '" + scriptName + "' has no runnable run() entry"
                    : "Event handler bind failed: " + bindError.luaMessage,
                bindError.logiaLoc.line,
                bindError.logiaLoc.column);
            return false;
        }
    }
    _impl->tasks.cancelOwner(scriptName);
    if (ctx.kind != logia::LogiaHostKind::EventHandler) _impl->unsubscribeEventConnections(scriptName);
    if (hadPrior && ctx.strictSemantics && ctx.expectSelf) {
        sol::table module=_impl->scripts.at(scriptName);
        sol::object callback=module["on_reload"], instances=module["_instanceState"];
        if(callback.is<sol::function>()&&instances.is<sol::table>()) {
            std::vector<void*> receivers;
            for(const auto& entry:instances.as<sol::table>()) {
                if(entry.first.is<void*>())receivers.push_back(entry.first.as<void*>());
                else if(entry.first.is<sol::table>())for(const auto& [receiver,self]:_impl->actorSelf)
                    if(self.pointer()==entry.first.as<sol::table>().pointer())receivers.push_back(receiver);
            }
            for(auto* receiver:receivers) {
                auto actor=_impl->actorSelf.find(receiver);
                // The module replacement has committed. Hook failures are runtime
                // diagnostics; they do not roll back already applied engine effects.
                callLifecycleImpl(scriptName,"on_reload",receiver,nullptr,actor==_impl->actorSelf.end()?nullptr:static_cast<ayt::entity::ActorScriptComponent*>(receiver));
            }
        }
    }
    return true;
}

std::vector<std::string> LogiaRuntimeBridge::scriptDependencies(const std::string& name) const
{
    if (!_impl || !_impl->requireOwnerThread("scriptDependencies")) return {};
    auto it = _impl->dependencies.find(name);
    return it == _impl->dependencies.end() ? std::vector<std::string>{} : it->second;
}

bool LogiaRuntimeBridge::loadScriptPackage(const std::string& path, std::vector<logia::CompilerError>& errors)
{
    errors.clear();
    if (!_impl || !_impl->requireOwnerThread("loadScriptPackage")) return false;
    auto package = logia::readLogiaPackage(path);
    if (!package.success) { for (const auto& d : package.diagnostics) errors.push_back(d.toCompilerError()); return false; }
    for (const auto& [name, signature] : package.context.hostFunctions) {
        auto entry = _impl->hostFunctions.find(name);
        if (entry == _impl->hostFunctions.end() || entry->second.signature != signature) {
            errors.emplace_back(logia::ErrorCode::InvalidOperation, "required package host provider unavailable or incompatible: " + name, 0, 0);
            return false;
        }
    }
    return reloadScript(package.scriptName, package.source, package.context, errors);
}

// S3.8b (LG-07) — ToolRunner one-shot entry point.
//
// Composes three pieces:
//   1. loadScript under the Tool host context (cached under its
//      own (source, ctx, version) slot — separate from Component
//      runs of the same source).
//   2. callLifecycle(name, "run", nullptr, nullptr) — dispatches
//      the no-self / no-args signature that LuaCodegen emits under
//      ctx.expectSelf = false.
//   3. Returns true iff BOTH the load and the run dispatch
//      succeeded. On any failure, `errors` is populated and the
//      function returns false.
bool LogiaRuntimeBridge::runTool(const std::string& scriptName,
                                 const std::string& logiaSource,
                                 std::vector<logia::CompilerError>& errors)
{
    errors.clear();
    if (!loadScript(scriptName, logiaSource,
                    logia::toolLogiaHostContext(), errors)) {
        return false;
    }
    // callLifecycle's `run` branch passes zero args to the Lua
    // function (the no-self contract). We pass nullptr for both
    // receiver and arg2 for clarity; callLifecycle ignores them on
    // the `run` path.
    if (callLifecycle(scriptName, "run", nullptr, nullptr)) return true;
    const auto runtimeError = getLastError();
    errors.emplace_back(
        logia::ErrorCode::InvalidOperation,
        runtimeError.luaMessage.empty()
            ? "Tool '" + scriptName + "' has no runnable run() entry"
            : "Tool run failed: " + runtimeError.luaMessage,
        runtimeError.logiaLoc.line,
        runtimeError.logiaLoc.column);
    return false;
}

bool LogiaRuntimeBridge::loadEventHandler(const std::string& scriptName,
                                          const std::string& logiaSource,
                                          std::vector<logia::CompilerError>& errors)
{
    if (!_impl->requireOwnerThread("loadEventHandler")) {
        errors.clear();
        errors.emplace_back(logia::ErrorCode::InvalidOperation,
                            "loadEventHandler must run on the Lua runtime owner thread",
                            0, 0);
        return false;
    }
    errors.clear();
    if (_impl->scripts.find(scriptName) != _impl->scripts.end()) {
        return reloadScript(scriptName, logiaSource,
                            logia::eventHandlerLogiaHostContext(), errors);
    }
    if (!loadScript(scriptName, logiaSource,
                    logia::eventHandlerLogiaHostContext(), errors)) {
        return false;
    }
    // Bind entry: run() registers ambient event.subscribe handlers.
    _impl->unsubscribeEventConnections(scriptName);
    if (callLifecycle(scriptName, "run", nullptr, nullptr)) return true;
    const auto runtimeError = getLastError();
    _impl->unsubscribeEventConnections(scriptName);
    _impl->scripts.erase(scriptName);
    _impl->sourceMaps.erase(scriptName);
    errors.emplace_back(
        logia::ErrorCode::InvalidOperation,
        runtimeError.luaMessage.empty()
            ? "Event handler '" + scriptName + "' has no runnable run() entry"
            : "Event handler bind failed: " + runtimeError.luaMessage,
        runtimeError.logiaLoc.line,
        runtimeError.logiaLoc.column);
    return false;
}

// S3.6 — compile-cache observability. Counters live on _impl so the
// public methods delegate without holding a separate state.
std::size_t LogiaRuntimeBridge::compileCacheHitCount() const noexcept
{
    return _impl && _impl->requireOwnerThread("compileCacheHitCount")
        ? _impl->_compileHits
        : 0u;
}

std::size_t LogiaRuntimeBridge::compileCacheMissCount() const noexcept
{
    return _impl && _impl->requireOwnerThread("compileCacheMissCount")
        ? _impl->_compileMisses
        : 0u;
}

void LogiaRuntimeBridge::resetCompileCacheCounters() noexcept
{
    if (!_impl || !_impl->requireOwnerThread("resetCompileCacheCounters")) return;
    _impl->_compileHits = 0;
    _impl->_compileMisses = 0;
}

void LogiaRuntimeBridge::clearCompileCache() noexcept
{
    if (!_impl || !_impl->requireOwnerThread("clearCompileCache")) return;
    _impl->_compileCache.clear();
}

bool LogiaRuntimeBridge::hasScript(const std::string& scriptName) const
{
    if (!_impl || !_impl->requireOwnerThread("hasScript")) return false;
    return _impl->scripts.find(scriptName) != _impl->scripts.end();
}

bool LogiaRuntimeBridge::callLifecycle(const std::string& scriptName,
                                       const std::string& methodName,
                                       void* receiver,
                                       void* arg2)
{
    return callLifecycleImpl(scriptName, methodName, receiver, arg2, nullptr);
}

bool LogiaRuntimeBridge::callActorLifecycle(
    const std::string& scriptName, const std::string& methodName,
    ayt::entity::ActorScriptComponent& actor, void* arg2)
{
    return callLifecycleImpl(scriptName, methodName, &actor, arg2, &actor);
}

void LogiaRuntimeBridge::releaseInstance(const std::string& scriptName, void* receiver)
{
    if (!_impl || !_impl->requireOwnerThread("releaseInstance") || !receiver) return;
    if (_impl->debugActor == receiver) stopDebug();
    _impl->tasks.cancelOwner(scriptName + "/instance/"
        + std::to_string(reinterpret_cast<std::uintptr_t>(receiver)));
    auto it = _impl->scripts.find(scriptName);
    if (it != _impl->scripts.end()) {
        auto actor = _impl->actorSelf.find(receiver);
        sol::object receiverKey = actor == _impl->actorSelf.end() ? sol::make_object(_impl->lua,receiver) : sol::make_object(_impl->lua,actor->second);
        for (const char* key : {"_instanceState", "_previousState", "_instanceSignals"}) {
            sol::object data = it->second[key];
            if (data.is<sol::table>()) data.as<sol::table>()[receiverKey] = sol::nil;
        }
    }
    _impl->actorSelf.erase(receiver);
    _impl->actorOwners.erase(receiver);
    _impl->unsubscribeEventConnections(scriptName + "/instance/"
        + std::to_string(reinterpret_cast<std::uintptr_t>(receiver)));
}


void LogiaRuntimeBridge::stopDebug() {
    if (!_impl || !_impl->requireOwnerThread("stopDebug"))return;
    if(_impl->debugger.executing())return;
    _impl->debugger.stop(); _impl->debugActor=nullptr; _impl->debugScript.clear();
}
void LogiaRuntimeBridge::setDebugBreakpoints(std::vector<LogiaDebugBreakpoint> points) {
    if (_impl && _impl->requireOwnerThread("setDebugBreakpoints"))_impl->debugger.breakpoints=std::move(points);
}
bool LogiaRuntimeBridge::startDebugActorLifecycle(const std::string& name,const std::string& method,
                                                 ayt::entity::ActorScriptComponent& actor) {
    if(!_impl || !_impl->requireOwnerThread("startDebugActorLifecycle") || !_impl->_luaLive)return false;
    auto module=_impl->scripts.find(name); if(module==_impl->scripts.end())return false;
    sol::protected_function fn=module->second[method]; if(!fn.valid() || method=="run")return false;
    stopDebug();
    auto [it,inserted]=_impl->actorSelf.try_emplace(&actor,_impl->lua.create_table());
    refreshActorSelf(_impl->lua,it->second,actor);
    const auto owner=name+"/instance/"+std::to_string(reinterpret_cast<std::uintptr_t>(&actor));
    _impl->actorOwners[&actor]=owner; _impl->debugActor=&actor; _impl->debugScript=name;
    _impl->enterEventOwner(owner);
    bool result=_impl->debugger.start(_impl->lua,fn,sol::make_object(_impl->lua,it->second),name,_impl->sourceMaps[name]);
    _impl->leaveEventOwner(); return result;
}
bool LogiaRuntimeBridge::resumeDebug(LogiaDebugCommand command) {
    if(!_impl || !_impl->requireOwnerThread("resumeDebug") || !_impl->debugActor)return false;
    const auto owner=_impl->debugScript+"/instance/"+std::to_string(reinterpret_cast<std::uintptr_t>(_impl->debugActor));
    _impl->enterEventOwner(owner); bool result=_impl->debugger.resume(command); _impl->leaveEventOwner(); return result;
}
std::vector<LogiaTaskInspection> LogiaRuntimeBridge::inspectTasks() const {
    return _impl && _impl->requireOwnerThread("inspectTasks") ? _impl->tasks.inspect() : std::vector<LogiaTaskInspection>{};
}
LogiaDebugSnapshot LogiaRuntimeBridge::debugSnapshot() const {
    if(!_impl || !_impl->requireOwnerThread("debugSnapshot"))return {};
    auto result=_impl->debugger.snapshot(); result.tasks=_impl->tasks.inspect();
    if(result.status==LogiaDebugStatus::Error) {
        const auto location=translateLuaErrorToLogia(result.script,result.error,_impl->sourceMaps);
        if(location.line>0)
            result.error=(location.file.empty()?result.script:location.file)+":"
                +std::to_string(location.line)+":"+std::to_string(location.column)+": "+result.error;
    }
    if(_impl->debugActor) {
        auto module=_impl->scripts.find(_impl->debugScript);
        auto self=_impl->actorSelf.find(_impl->debugActor);
        if(module!=_impl->scripts.end() && self!=_impl->actorSelf.end()) {
            sol::object states=module->second["_instanceState"];
            if(states.is<sol::table>()) { sol::object bag=states.as<sol::table>()[self->second];
                if(bag.is<sol::table>())result.state=ScriptDebugger::inspectTable(bag.as<sol::table>()); }
        }
    }
    return result;
}

bool LogiaRuntimeBridge::registerProjectEvent(const std::string& alias,const std::vector<std::string>& types) {
    if(!_impl || !_impl->requireOwnerThread("registerProjectEvent"))return false;
    _impl->ensureLua();return _impl->projectEvents.registerSchema(alias,types);
}
bool LogiaRuntimeBridge::emitProjectEvent(const std::string& alias,std::vector<ScriptHostValue> values) {
    if(!_impl || !_impl->requireOwnerThread("emitProjectEvent") || !_impl->_luaLive)return false;
    if(_impl->debugger.active()) { _impl->projectEvents.error="stop debug before external event delivery";return false; }
    if(_impl->eventOwnerStack.empty())_impl->resetExecutionBudget();
    return _impl->projectEvents.emit(alias,std::move(values));
}
std::string LogiaRuntimeBridge::projectEventError() const {
    return _impl && _impl->requireOwnerThread("projectEventError")?_impl->projectEvents.error:std::string{};
}
void LogiaRuntimeBridge::bindWorld(ayt::entity::World* world, const std::string& assetsRoot)
{
    if (_impl && _impl->requireOwnerThread("bindWorld")) _impl->worldFacade.bind(world, assetsRoot);
}

bool LogiaRuntimeBridge::registerHostFunction(const std::string& name,
    const logia::HostFunctionSignature& signature, ScriptHostFunction function)
{
    if (!_impl || !_impl->requireOwnerThread("registerHostFunction") || !function) return false;
    _impl->ensureLua();
    auto dot = name.find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 == name.size() || name.find('.', dot + 1) != std::string::npos) return false;
    auto identifier = [](std::string_view value) {
        if (value.empty() || !(std::isalpha(static_cast<unsigned char>(value.front())) || value.front() == '_')) return false;
        for (char c : value) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
        return true;
    };
    const auto space = name.substr(0, dot), member = name.substr(dot + 1);
    if (!identifier(space) || !identifier(member) || space.starts_with('_') || member.starts_with('_')) return false;
    for (const char* reserved : {"entity", "input", "time", "event", "log", "vec2", "vec3", "quat", "array", "math", "string", "table", "utf8", "tasks"})
        if (space == reserved) return false;
    auto scalar = [](const std::string& type) { return type == "int" || type == "float" || type == "bool" || type == "string" || type == "vec3"; };
    for (const auto& type : signature.parameters) if (!scalar(type)) return false;
    if (signature.result != "void" && !scalar(signature.result)) return false;
    _impl->hostFunctions[name] = {signature, std::move(function)};
    sol::object current = _impl->lua[space];
    sol::table table = current.is<sol::table>() ? current.as<sol::table>() : _impl->lua.create_table();
    table[member] = [this, name](sol::variadic_args args) -> sol::object {
        auto found = _impl->hostFunctions.find(name);
        if (found == _impl->hostFunctions.end()) throw std::runtime_error("Logia host provider is unavailable: " + name);
        // Copy the provider so self-unregistration cannot invalidate a running call.
        const auto entry = found->second;
        if (args.size() != entry.signature.parameters.size()) throw std::runtime_error("Logia host argument count mismatch");
        std::vector<ScriptHostValue> values;
        for (size_t i = 0; i < args.size(); ++i) {
            sol::object value = args[i]; const auto& type = entry.signature.parameters[i];
            if (type == "int" && value.is<lua_Integer>()) values.emplace_back(static_cast<std::int64_t>(value.as<lua_Integer>()));
            else if (type == "int" && value.is<double>() && std::isfinite(value.as<double>())
                     && std::trunc(value.as<double>()) == value.as<double>()
                     && value.as<double>() >= -9223372036854775808.0
                     && value.as<double>() < 9223372036854775808.0)
                values.emplace_back(static_cast<std::int64_t>(value.as<double>()));
            else if (type == "float" && value.is<double>() && std::isfinite(value.as<double>())) values.emplace_back(value.as<double>());
            else if (type == "bool" && value.is<bool>()) values.emplace_back(value.as<bool>());
            else if (type == "string" && value.is<std::string>()) values.emplace_back(value.as<std::string>());
            else if (type == "vec3" && value.is<sol::table>()) {
                auto t = value.as<sol::table>(); ayt::math::FVector3 vector;
                auto field = [&](const char* key) {
                    sol::object v=t[key];
                    if(!v.is<double>() || !std::isfinite(v.as<double>()) || std::abs(v.as<double>())>std::numeric_limits<float>::max())
                        throw std::runtime_error("Logia host vec3 field is invalid");
                    return static_cast<float>(v.as<double>());
                };
                vector.x=field("x");vector.y=field("y");vector.z=field("z");values.emplace_back(vector);
            }
            else throw std::runtime_error("Logia host argument type mismatch");
        }
        const auto result = entry.function(values);
        const auto& type = entry.signature.result;
        const bool valid = (type == "void" && std::holds_alternative<std::monostate>(result))
            || (type == "int" && std::holds_alternative<std::int64_t>(result))
            || (type == "float" && std::holds_alternative<double>(result) && std::isfinite(std::get<double>(result)))
            || (type == "bool" && std::holds_alternative<bool>(result))
            || (type == "string" && std::holds_alternative<std::string>(result))
            || (type == "vec3" && std::holds_alternative<ayt::math::FVector3>(result)
                && std::isfinite(std::get<ayt::math::FVector3>(result).x)
                && std::isfinite(std::get<ayt::math::FVector3>(result).y)
                && std::isfinite(std::get<ayt::math::FVector3>(result).z));
        if (!valid) throw std::runtime_error("Logia host result violates registered signature");
        return std::visit([this](const auto& value) -> sol::object {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::monostate>) return sol::make_object(_impl->lua, sol::nil);
            else if constexpr (std::is_same_v<T, ayt::math::FVector3>) {
                auto table = _impl->lua.create_table();table["x"]=value.x;table["y"]=value.y;table["z"]=value.z;
                return sol::make_object(_impl->lua,table);
            }
            else return sol::make_object(_impl->lua, value);
        }, result);
    };
    _impl->lua[space] = table;
    clearCompileCache();
    return true;
}
void LogiaRuntimeBridge::unregisterHostFunction(const std::string& name)
{
    if (!_impl || !_impl->requireOwnerThread("unregisterHostFunction")) return;
    _impl->hostFunctions.erase(name);
    clearCompileCache();
}
ayt::entity::Entity* LogiaRuntimeBridge::resolveEntityToken(std::int64_t token) {
    return _impl && _impl->requireOwnerThread("resolveEntityToken") ? _impl->worldFacade.resolve(token) : nullptr;
}
std::int64_t LogiaRuntimeBridge::entityToken(ayt::entity::Entity* entity) {
    return _impl && _impl->requireOwnerThread("entityToken") ? _impl->worldFacade.expose(entity) : 0;
}
ayt::entity::World* LogiaRuntimeBridge::boundWorld() const {
    return _impl && _impl->requireOwnerThread("boundWorld") ? _impl->worldFacade.boundWorld() : nullptr;
}
std::string LogiaRuntimeBridge::boundAssetsRoot() const {
    return _impl && _impl->requireOwnerThread("boundAssetsRoot") ? _impl->worldFacade.boundAssetsRoot() : std::string{};
}
std::uint64_t LogiaRuntimeBridge::worldGeneration() const {
    return _impl && _impl->requireOwnerThread("worldGeneration") ? _impl->worldFacade.generation() : 0;
}
void LogiaRuntimeBridge::flushWorldCommands()
{
    if (_impl && _impl->requireOwnerThread("flushWorldCommands")) _impl->worldFacade.flush();
}

void LogiaRuntimeBridge::resetInstanceState(const std::string& scriptName)
{
    if (!_impl || !_impl->requireOwnerThread("resetInstanceState")) return;
    auto it = _impl->scripts.find(scriptName);
    if (it == _impl->scripts.end()) return;
    it->second["_instanceState"] = _impl->lua.create_table();
    it->second["_previousState"] = sol::nil;
    it->second["_previousSchema"] = sol::nil;
}

LogiaRuntimeBridge::PersistentStateResult LogiaRuntimeBridge::snapshotPersistentState(
    const std::string& name, void* receiver)
{
    if (!_impl || !_impl->requireOwnerThread("snapshotPersistentState") || !_impl->_luaLive)
        return {false, {}, "persistence requires the live runtime owner thread"};
    auto found=_impl->scripts.find(name);
    if(found==_impl->scripts.end() || !receiver) return {false, {}, "unknown script or receiver"};
    try {
        if(_impl->eventOwnerStack.empty()) _impl->resetExecutionBudget();
        return captureScriptState(_impl->lua,found->second,_impl->persistentSelf(receiver),name);
    } catch(const std::exception& error) { return {false, {}, error.what()}; }
}
LogiaRuntimeBridge::PersistentStateResult LogiaRuntimeBridge::restorePersistentState(
    const std::string& name, void* receiver, const std::string& json)
{
    if (!_impl || !_impl->requireOwnerThread("restorePersistentState") || !_impl->_luaLive)
        return {false, {}, "persistence requires the live runtime owner thread"};
    auto found=_impl->scripts.find(name);
    if(found==_impl->scripts.end() || !receiver) return {false, {}, "unknown script or receiver"};
    if(_impl->debugger.active()) return {false, {}, "stop the debug session before persistent restore"};
    if(_impl->restoringState) return {false, {}, "recursive persistent restore is forbidden"};
    _impl->restoringState=true;
    struct Guard { bool& active; ~Guard(){active=false;} } guard{_impl->restoringState};
    const auto owner=name+"/instance/"+std::to_string(reinterpret_cast<std::uintptr_t>(receiver));
    _impl->enterEventOwner(owner);
    struct OwnerGuard { Impl* impl; ~OwnerGuard(){impl->leaveEventOwner();} } ownerGuard{_impl.get()};
    PersistentStateResult result;
    try {
        if(_impl->eventOwnerStack.size()==1) _impl->resetExecutionBudget();
        result=applyScriptState(_impl->lua,found->second,_impl->persistentSelf(receiver),name,json);
    } catch(const std::exception& error) { return {false, {}, error.what()}; }
    if(!result.success) return result;
    _impl->tasks.cancelOwner(owner);
    _impl->unsubscribeEventConnections(owner);
    sol::object hook=found->second["on_restore"];
    if(hook.is<sol::function>()) {
        const bool actor=_impl->actorSelf.contains(receiver);
        if(!callLifecycleImpl(name,"on_restore",receiver,nullptr,
            actor ? static_cast<ayt::entity::ActorScriptComponent*>(receiver) : nullptr)) {
            result.success=false;
            result.error="state restored but on_restore failed: "+getLastError().luaMessage;
        }
    }
    return result;
}
bool LogiaRuntimeBridge::callLifecycleImpl(const std::string& scriptName,
                                           const std::string& methodName,
                                           void* receiver, void* arg2,
                                           ayt::entity::ActorScriptComponent* actor)
{
    if (!_impl || !_impl->requireOwnerThread("callLifecycle")
        || !_impl->_luaLive) {
        return false;
    }
    if (_impl->debugger.active()) return false;
    struct DestroyGuard {
        LogiaRuntimeBridge* bridge; const std::string& script; void* receiver;
        ~DestroyGuard() { if (receiver) bridge->releaseInstance(script, receiver); }
    } destroyGuard{this, scriptName, methodName == "on_destroy" ? receiver : nullptr};
    auto it = _impl->scripts.find(scriptName);
    if (it == _impl->scripts.end()) {
        return false;
    }

    sol::table M = it->second;
    sol::protected_function fn = M[methodName];
    if (!fn.valid()) {

        return false;
    }

    sol::object self;
    if (actor) {
        auto [itSelf, inserted] = _impl->actorSelf.try_emplace(actor,
            _impl->lua.create_table());
        sol::table& table = itSelf->second;
        _impl->actorOwners[actor] = scriptName + "/instance/" + std::to_string(reinterpret_cast<std::uintptr_t>(actor));
        (void)inserted;
        refreshActorSelf(_impl->lua, table, *actor);
        self = sol::make_object(_impl->lua, table);
    } else {
        self = sol::make_object(_impl->lua, receiver);
    }

    _impl->enterEventOwner(receiver ? scriptName + "/instance/"
        + std::to_string(reinterpret_cast<std::uintptr_t>(receiver)) : scriptName);
    struct EventOwnerGuard {
        Impl* impl;
        ~EventOwnerGuard() { impl->leaveEventOwner(); }
    } eventOwnerGuard{_impl.get()};

    // `receiver` is the ScriptComponent*. S2 changed the Lua `self`
    // argument from the scriptName string (S1 placeholder) to the
    // actual receiver pointer — sol2 5.5+ pushes a raw typed pointer
    // through lua_pushlightuserdata without an explicit wrapper.
    if(!_impl->restoringState) _impl->resetExecutionBudget();
    sol::protected_function_result r;
    if (methodName == "on_update") {
        // on_update(self, dt) — second param from arg2 pointer.
        float dt = arg2 ? *static_cast<float*>(arg2) : 0.0f;
        r = fn.call(self, dt);
    } else if (methodName == "on_start") {
        // on_start(self, entity) — entity passed as lightuserdata.
        r = fn.call(self, arg2);
    } else if (methodName == "run") {
        // S3.8b (LG-07): Tool host's run() takes NO args — neither
        // self nor a dt / entity. The ToolRunner passes nullptr for
        // receiver; the generated Lua signature is `function M.run()`
        // (no self) when the host context's expectSelf is false.
        r = fn.call();
    } else {
        // on_destroy(self) — no extra args.
        r = fn.call(self);
    }

    if (!r.valid()) {
        sol::error err = r;
        std::string msg = err.what();
        // S5 ED-03 (2026-07-15): capture the raw Lua message AND
        // attempt to translate the first Lua frame back to the
        // originating Logia source line. The translated form is
        // exposed via `getLastError()` for in-process callers
        // (tests, editor / IDE hosts); the existing
        // `ayt::log::error(...)` call is enriched with the
        // translated location when available, so dev-facing log
        // output also points at the right Logia source line.
        _impl->_lastError.luaMessage = msg;
        _impl->_lastError.scriptName = scriptName;
        _impl->_lastError.logiaLoc = translateLuaErrorToLogia(
            scriptName, msg, _impl->sourceMaps);
        _impl->_lastError.translated =
            (_impl->_lastError.logiaLoc.line > 0);
        if (_impl->_lastError.translated) {
            // S5 ED-03 (2026-07-15): enriched log line. The
            // "<input>" placeholder marks the anchor as the
            // bridge-side translation (the originating .logia
            // path is not plumbed through loadScript today —
            // future slice could populate it from caller
            // context).
            ayt::log::error("Logia call '%s.%s' failed at %s:%d:%d: %s",
                            scriptName.c_str(), methodName.c_str(),
                            "<input>",
                            _impl->_lastError.logiaLoc.line,
                            _impl->_lastError.logiaLoc.column,
                            msg.c_str());
        } else {
            // S5 ED-03 (2026-07-15): pre-ED-03 log format — fall
            // back to the raw Lua-line-prefixed message when no
            // Logia anchor is available.
            ayt::log::error("Logia call '%s.%s' failed: %s",
                            scriptName.c_str(), methodName.c_str(), msg.c_str());
        }

        return false;
    }
    if (actor) {
        commitActorSelf(_impl->actorSelf.at(actor), *actor);

    }
    // S5 ED-03 (2026-07-15): successful lifecycle call clears any
    // prior `_lastError`. This matches the semantics spelled out
    // in the header doc ("reset on every successful lifecycle
    // call") — a host that polls `getLastError()` between
    // dispatch ticks sees a clean state on success.
    _impl->_lastError = LogiaRuntimeBridge::TranslatedRuntimeError{};
    return true;
}

// S5 ED-03 (2026-07-15): parse a `[string "..."]:N:` frame out of
// a sol::error traceback and translate `N` via the per-script
// source map. Returns the translated Logia SourceLocation when
// the lookup succeeds, else `{}` (which signals "untranslatable"
// — caller's `translated` flag becomes false).
//
// Sol2's `sol::error::what()` returns the traceback Lua itself
// would have printed, which can include multiple `[string "..."]:N:`
// frames (one per stack frame in Lua-land). We extract the FIRST
// matching Lua line number — that's typically the actual error
// site, not an intermediate stack frame in a Lua helper.
//
// Examples of traceback shapes:
//   "[string \"...\"]:42: attempt to index a nil value (local 'self')"
//   "[string \"...\"]:42: attempt to perform arithmetic on a nil value\nstack traceback:\n\t[string \"...\"]:42: in main chunk"
namespace {

logia::SourceLocation translateLuaErrorToLogia(
    const std::string& scriptName,
    const std::string& luaMessage,
    const std::unordered_map<std::string, logia::LogiaSourceMap>& sourceMaps)
{
    // Walk the message looking for "[string \"", then "]:", then
    // a digit run, then ":". The first successful parse wins.
    // Returns SourceLocation{} (line 0) when no frame parses or
    // no source map is registered for `scriptName`.
    auto mapIt = sourceMaps.find(scriptName);
    if (mapIt == sourceMaps.end()) {
        return {};
    }
    const logia::LogiaSourceMap& map = mapIt->second;
    std::size_t cursor = 0;
    while (cursor < luaMessage.size()) {
        auto openQuote = luaMessage.find("[string \"", cursor);
        if (openQuote == std::string::npos) return {};
        auto lineMarker = luaMessage.find("]:", openQuote);
        if (lineMarker == std::string::npos) return {};
        if (luaMessage.substr(openQuote, lineMarker-openQuote).find("logia:"+scriptName+"\"") == std::string::npos) {
            cursor=lineMarker+2; continue;
        }
        std::size_t lineStart = lineMarker + 2;  // skip past "]:"
        // Skip non-digit prefix (defensive — Lua always emits a
        // digit at this position, but be robust to future Lua
        // versions adding prefixes).
        while (lineStart < luaMessage.size()
               && !std::isdigit(static_cast<unsigned char>(luaMessage[lineStart]))) {
            ++lineStart;
        }
        std::size_t lineEnd = lineStart;
        while (lineEnd < luaMessage.size()
               && std::isdigit(static_cast<unsigned char>(luaMessage[lineEnd]))) {
            ++lineEnd;
        }
        if (lineEnd == lineStart) return {};
        int luaLine = std::atoi(
            luaMessage.substr(lineStart, lineEnd - lineStart).c_str());
        if (luaLine > 0) {
            return map.lookup(luaLine);
        }
        cursor = lineEnd + 1;
    }
    return {};
}

} // namespace

// S5 ED-03 (2026-07-15): public accessor.
void LogiaRuntimeBridge::tickTasks(float deltaTime)
{
    if (!_impl || !_impl->requireOwnerThread("tickTasks") || !_impl->_luaLive) return;
    if (_impl->debugger.active()) return;
    _impl->resetExecutionBudget();
    for (const auto& [receiver, table] : _impl->actorSelf) refreshActorSelf(_impl->lua, table, *static_cast<ayt::entity::ActorScriptComponent*>(receiver));
    try { _impl->tasks.tick(deltaTime); }
    catch (const std::exception& error) { _impl->_lastError.luaMessage = error.what(); return; }
    const auto message = _impl->tasks.errorMessage();
    if (!message.empty()) {
        const auto owner = _impl->tasks.errorOwner();
        const auto script = owner.substr(0, owner.find("/instance/"));
        _impl->_lastError.luaMessage = message;
        _impl->_lastError.scriptName = script;
        _impl->_lastError.logiaLoc = translateLuaErrorToLogia(script, message, _impl->sourceMaps);
        _impl->_lastError.translated = _impl->_lastError.logiaLoc.line > 0;
        ayt::log::error("Logia task '%s': %s", owner.c_str(), message.c_str());
    }
}

LogiaRuntimeBridge::TranslatedRuntimeError
LogiaRuntimeBridge::getLastError() const noexcept
{
    if (!_impl || !_impl->requireOwnerThread("getLastError")) return {};
    auto result = _impl->_lastError;
    static const std::regex frame(R"re(\[string "logia:([^"]+)"\]:(\d+):([^\n]*))re");
    for (std::sregex_iterator i(result.luaMessage.begin(), result.luaMessage.end(), frame), end; i != end; ++i) {
        auto map = _impl->sourceMaps.find((*i)[1].str());
        if (map == _impl->sourceMaps.end()) continue;
        try { auto loc = map->second.lookup(std::stoi((*i)[2].str())); if(loc.line>0) result.frames.push_back({loc,(*i)[3].str()}); }
        catch (const std::exception&) {}
    }
    return result;
}

// ------------------------------------------------------------
// S3.5 — ambient API: tick -> time.delta/time.total
// ------------------------------------------------------------

void LogiaRuntimeBridge::tickAmbient(float scaledDelta)
{
    if (!_impl || !_impl->requireOwnerThread("tickAmbient")
        || !_impl->_luaLive) return;
    if (scaledDelta < 0.0f) scaledDelta = 0.0f;
    _impl->_currentDelta = scaledDelta;
    _impl->_totalElapsed += scaledDelta;
    // Mirror onto the `time` table so scripts that hold a reference
    // to the table see fresh values without going through the
    // bridge's accessor methods. This matches the S3.5 ambient
    // expectation that `time.delta` is a number read each frame.
    sol::table timeTbl = _impl->lua["time"];
    if (timeTbl.valid()) {
        timeTbl["delta"] = static_cast<double>(scaledDelta);
        timeTbl["total"] = static_cast<double>(_impl->_totalElapsed);
    }
}

float LogiaRuntimeBridge::currentDelta() const noexcept
{
    return _impl && _impl->requireOwnerThread("currentDelta")
        ? _impl->_currentDelta
        : 0.0f;
}

float LogiaRuntimeBridge::totalElapsed() const noexcept
{
    return _impl && _impl->requireOwnerThread("totalElapsed")
        ? _impl->_totalElapsed
        : 0.0f;
}

void LogiaRuntimeBridge::setInputProvider(InputProvider* provider) noexcept
{
    if (!_impl || !_impl->requireOwnerThread("setInputProvider")) return;
    _impl->_input = provider ? provider : &g_defaultInputProvider;
}

LogiaRuntimeBridge::InputProvider* LogiaRuntimeBridge::inputProvider() const noexcept
{
    return _impl && _impl->requireOwnerThread("inputProvider")
        ? _impl->_input
        : &g_defaultInputProvider;
}

void* LogiaRuntimeBridge::implHandle()
{
    return _impl && _impl->requireOwnerThread("implHandle")
        ? _impl.get()
        : nullptr;
}

std::string LogiaRuntimeBridge::getLuaGlobalString(const char* name) const
{
    if (_impl == nullptr || !_impl->requireOwnerThread("getLuaGlobalString")
        || name == nullptr || !_impl->_luaLive) return {};
    sol::object obj = _impl->lua[name];
    if (obj.is<std::string>()) {
        return obj.as<std::string>();
    }
    return {};
}

bool LogiaRuntimeBridge::tryGetLuaGlobalNumber(const char* name, double& out) const
{
    if (_impl == nullptr || !_impl->requireOwnerThread("tryGetLuaGlobalNumber")
        || name == nullptr || !_impl->_luaLive) return false;
    sol::object obj = _impl->lua[name];
    if (!obj.valid()) return false;
    if (obj.get_type() == sol::type::number) {
        out = obj.as<double>();
        return true;
    }
    return false;
}

} // namespace ayt::script
