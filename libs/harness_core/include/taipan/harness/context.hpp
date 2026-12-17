// SPDX-License-Identifier: MIT
// libs/harness_core — lightweight Cordis-like microkernel (Wave 4.2b).
//
// `taipan::harness` (ALIAS `taipan_harness_core`): Context + EventBus +
// ServiceRegistry + IPlugin. Compact (~175 lines, no variadic template
// machinery, no reflection in this TU) so g++-16 -freflection compiles the
// header instantly (INTENTS.md §2, AGENTS.md §4/§7).
//
// EventBus: typed `on<Event>(handler)` -> move-only RAII event_subscription;
// `emit(const Event&)` dispatches to live handlers (snapshot semantics).
// ServiceRegistry: `provide<T>(T*)` (borrowed pointer) / `inject<T>() -> T*`.
// IPlugin: `virtual ~IPlugin()`, `on_mount(Context&)`, `on_dispose()`.
// Context: hierarchical `fork()`; `dispose()` and ~Context() unsubscribe every
// owned subscription and call on_dispose() of every plugin — recursively.

#ifndef TAIPAN_HARNESS_CONTEXT_HPP
#define TAIPAN_HARNESS_CONTEXT_HPP

#include <algorithm>
#include <any>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace taipan::harness {

class Context;
class EventBus;

// --- RAII subscription guard ---------------------------------------------------

/// Move-only guard from EventBus::on<Event>(): destroy/reset unsubscribes
/// once; after dispose() the entry is already gone (no-op).
class event_subscription {
  public:
    event_subscription() noexcept = default;
    ~event_subscription() noexcept { reset(); }
    event_subscription(const event_subscription&) = delete;
    event_subscription(event_subscription&& other) noexcept
        : token_{std::exchange(other.token_, {})}
    {}
    event_subscription& operator=(event_subscription&& other) noexcept
    {
        if (this != &other) { reset(); token_ = std::exchange(other.token_, {}); }
        return *this;
    }

    /// Unsubscribe immediately. Idempotent.
    void reset() noexcept;

    [[nodiscard]] auto active() const noexcept -> bool { return token_ != nullptr; }

  private:
    explicit event_subscription(std::shared_ptr<struct subscription_token> token) noexcept
        : token_{std::move(token)}
    {}

    std::shared_ptr<struct subscription_token> token_;
    friend class EventBus;
};

/// Opaque handle owned by event_subscription; dispose/destructor calls
/// bus->erase(key, id) exactly once per token.
struct subscription_token {
    EventBus* bus{nullptr};
    std::type_index key{typeid(void)};
    int id{0};
};

// --- EventBus ------------------------------------------------------------------

/// Typed bus on std::type_index + type-erased `void(const void*)` handlers;
/// the type_index key makes the cast back to `const Event&` exact.
class EventBus {
  public:
    EventBus() noexcept = default;

    template <typename Event>
    [[nodiscard]] auto on(std::function<void(const Event&)> handler) -> event_subscription
    {
        const std::type_index key{typeid(Event)};
        const int id = next_id_++;
        auto token = std::make_shared<subscription_token>(subscription_token{this, key, id});
        handlers_[key].push_back(entry{id, [h = std::move(handler)](const void* p) {
            h(*static_cast<const Event*>(p));
        }});
        return event_subscription{std::move(token)};
    }

    template <typename Event>
    void emit(const Event& event)
    {
        const std::type_index key{typeid(Event)};
        auto it = handlers_.find(key);
        if (it == handlers_.end()) return;
        const auto snapshot = it->second;  // handlers added during emit are not re-invoked
        for (const auto& e : snapshot) e.call(std::addressof(event));
    }

    template <typename Event>
    [[nodiscard]] auto handler_count() const noexcept -> std::size_t
    {
        auto it = handlers_.find(std::type_index{typeid(Event)});
        return it == handlers_.end() ? 0 : it->second.size();
    }

    void erase(std::type_index key, int id) noexcept;  // subscription guard disposal

  private:
    struct entry {
        int id{};
        std::function<void(const void*)> call;
    };

    std::unordered_map<std::type_index, std::vector<entry>> handlers_;
    int next_id_{1};

    friend class event_subscription;
    friend struct subscription_token;
};

// --- ServiceRegistry -----------------------------------------------------------

/// Type-indexed borrowed service pointers (the owning plugin outlives the
/// Context that mounted them); provide<T>(T*) / inject<T>() -> T*.
class ServiceRegistry {
  public:
    template <typename T>
    void provide(T* ptr)
    {
        services_[std::type_index{typeid(T)}] = ptr;
    }

    template <typename T>
    [[nodiscard]] auto inject() noexcept -> T*
    {
        auto it = services_.find(std::type_index{typeid(T)});
        if (it == services_.end()) return nullptr;
        return std::any_cast<T*>(it->second);
    }

    template <typename T>
    void remove() noexcept
    {
        services_.erase(std::type_index{typeid(T)});
    }

  private:
    std::unordered_map<std::type_index, std::any> services_;
};

// --- IPlugin -------------------------------------------------------------------

/// Base for in-process plugins; on_dispose() runs exactly once on dispose()/~Context().
class IPlugin {
  public:
    virtual ~IPlugin() = default;
    virtual void on_mount(Context& ctx) = 0;
    virtual void on_dispose() noexcept {}

  protected:
    IPlugin() = default;
    IPlugin(const IPlugin&) = delete;
    IPlugin& operator=(const IPlugin&) = delete;
};

// --- Context -------------------------------------------------------------------

/// Hierarchical context: own EventBus/ServiceRegistry/plugins; fork() makes a
/// child owned by the parent (disposing the parent disposes children first).
class Context {
  public:
    Context() noexcept;
    ~Context() noexcept;

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    Context(Context&& other) noexcept;
    Context& operator=(Context&& other) noexcept;

    [[nodiscard]] auto bus() noexcept -> EventBus&;
    [[nodiscard]] auto registry() noexcept -> ServiceRegistry&;

    /// Install: on_mount(ctx) immediately; on_dispose() from dispose()/~Context() (once).
    void install(std::unique_ptr<IPlugin> plugin);

    /// Subscribe on this context's bus; the guard is owned here and unsubscribed
    /// automatically by dispose()/~Context(). bus()->on<Event>() = manual guard.
    template <typename Event>
    void subscribe(std::function<void(const Event&)> handler)
    {
        auto sub = bus_->on<Event>(std::move(handler));
        subscriptions_.push_back(std::move(sub));
    }

    /// Create a child context (own bus/registry/plugins) owned by this one.
    [[nodiscard]] auto fork() -> Context*;

    /// Dispose this context and children: unsubscribe owned subscriptions,
    /// call on_dispose() on every plugin (children first). Idempotent, noexcept.
    void dispose() noexcept;

    [[nodiscard]] auto is_disposed() const noexcept -> bool;

  private:
    std::unique_ptr<EventBus> bus_;
    std::unique_ptr<ServiceRegistry> registry_;
    std::vector<std::unique_ptr<IPlugin>> plugins_;
    std::vector<event_subscription> subscriptions_;
    std::vector<std::unique_ptr<Context>> children_;
    bool disposed_{false};
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_CONTEXT_HPP
