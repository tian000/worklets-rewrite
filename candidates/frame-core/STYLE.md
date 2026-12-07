# `frame-core` C++ Style & Safety Guide

This candidate follows **TigerStyle** combined with strict compiler-enforced C++20 and JSI safety rules.

## Compiler Flags (enforced on all `frame-core` targets)
All `frame-core` C++ targets (`host/CMakeLists.txt`, `android/CMakeLists.txt`, `RNWorklets.podspec`) compile with:
```
-Wall -Wextra -Werror -Wthread-safety -Wswitch-enum -Wshadow -Wimplicit-fallthrough
```

## Concurrency & Immutability Principle
**Zero locks via single-ownership & immutability; short mutexes for multi-field state machines.**
1. **Single-ownership / immutable data first:** Per-runtime caches (`RuntimeMaterializationCache`) and weak runtime back-pointers live directly on `GuardedRuntime` (no global mutex-guarded maps on UI/worker hot paths). `Frame`, `WorkletRecord`, and `OwnedMutableBuffer` are immutable once published.
2. **`std::atomic` for single scalars only** (`SharedNumberCell`, `OwnershipAround::fastOwner_`, `OwnedMutableBuffer::claimed_`).
3. **Short `worklets::Mutex` for multi-field TLA+ state machines (`StateMachines/*.h`):** annotate every mutex-guarded field with `FC_GUARDED_BY(mu_)` and every JSI-calling path with `FC_EXCLUDES(...)` so P8 (no lock held across JSI) is enforced at compile time.

## The 4 JSI Rules
1. **No raw `jsi::Runtime&` leaves the core (P2):** Every worklet runtime is accessed through `GuardedRuntime` + `ScopedGuardedRuntimeAccess`.
2. **Never store strong `jsi::Value` / `jsi::Object` inside C++ `HostObject`s or cross-runtime containers (P3):** Native → JS references must be `jsi::WeakObject` or encoded as immutable `Frame`s; per-runtime caches (`propNameCache`, `codeCache`, `workletCache`, `objectCache`) are always cleared *before* the underlying `jsi::Runtime` is destroyed.
3. **Return `jsi::PropNameID` by value (`jsi::PropNameID(rt, cached)`):** Never return a `const jsi::PropNameID&` pointing into a mutable `std::unordered_map` — recursive child hydration can rehash or evict the map and leave a dangling reference.
4. **Always report native payload size via `obj.setExternalMemoryPressure(rt, bytes)`:** Keeps Hermes GC informed of native `Frame` / `ArrayBuffer` / `Serializable` memory.

## TigerStyle Rules
- **Paired assertions (`FC_ASSERT`):** Assert preconditions and postconditions on buffer/node/string bounds (`nodeIdx < nodes.size()`, `off + len <= strings.size()`) and state-machine invariants.
- **Exhaustive `switch`:** Every `switch` over an `enum class` (`NodeKind`, `TypedArrayKind`, state-machine enums) handles every enumerator explicitly with no `default:` swallowing new variants (`-Wswitch-enum`).
- **Explicit named caps:** Every cache, queue, and recursion depth uses a named constant (`kPropNameCacheMaxEntries = 4096`, `kMaxSerializeDepth = 64`, `kLazyObjectKeyThreshold = 32`, `kCachePruneInterval = 256`).
- **Fixed-width integers:** Use `uint32_t`, `uint64_t`, `int32_t`, `size_t` for indices, lengths, hashes, and IDs.
- **Focused modules:** Keep each `.cpp` unit focused on one subsystem (`FrameCodec.cpp`, `Synchronizable.cpp`, `Shareable.cpp`, `RemoteFunctions.cpp`, `FrameCoreEngine.cpp`).
