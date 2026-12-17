// SPDX-License-Identifier: MIT
// libs/harness_core — Context/EventBus/ServiceRegistry/IPlugin internals.
//
// Deliberately boring: no templates (subscribe<T> lives in the header), no
// reflection, no STL algorithm tricks — g++-16 -freflection compiles this TU
// instantly (AGENTS.md §4, INTENTS.md §2).

#include "taipan/harness/context.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace taipan::harness {

void event_subscription::reset() noexcept
{
    if (token_) {
        token_->bus->erase(token_->key, token_->id);
        token_.reset();
    }
}

void EventBus::erase(std::type_index key, int id) noexcept
{
    auto it = handlers_.find(key);
    if (it == handlers_.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove_if(vec.begin(), vec.end(),
                             [id](const entry& e) { return e.id == id; }),
              vec.end());
    if (vec.empty()) handlers_.erase(it);
}

Context::Context() noexcept
    : bus_{std::make_unique<EventBus>()}, registry_{std::make_unique<ServiceRegistry>()}
{}

Context::~Context() noexcept { dispose(); }

Context::Context(Context&& other) noexcept
    : bus_{std::exchange(other.bus_, {})},
      registry_{std::exchange(other.registry_, {})},
      plugins_{std::move(other.plugins_)},
      subscriptions_{std::move(other.subscriptions_)},
      children_{std::move(other.children_)},
      disposed_{std::exchange(other.disposed_, true)}
{}

auto Context::operator=(Context&& other) noexcept -> Context&
{
    if (this != &other) {
        dispose();
        bus_ = std::exchange(other.bus_, {});
        registry_ = std::exchange(other.registry_, {});
        plugins_ = std::move(other.plugins_);
        subscriptions_ = std::move(other.subscriptions_);
        children_ = std::move(other.children_);
        disposed_ = std::exchange(other.disposed_, true);
    }
    return *this;
}

auto Context::bus() noexcept -> EventBus& { return *bus_; }

auto Context::registry() noexcept -> ServiceRegistry& { return *registry_; }

void Context::install(std::unique_ptr<IPlugin> plugin)
{
    if (!plugin) return;
    IPlugin* raw = plugin.get();
    plugins_.push_back(std::move(plugin));
    raw->on_mount(*this);
}

auto Context::fork() -> Context*
{
    auto child = std::make_unique<Context>();
    Context* raw = child.get();
    children_.push_back(std::move(child));
    return raw;
}

void Context::dispose() noexcept
{
    if (disposed_) return;
    disposed_ = true;
    for (auto& child : children_) child->dispose();
    for (auto& p : plugins_) p->on_dispose();
    subscriptions_.clear();  // RAII guards → erase from this context's bus
    children_.clear();       // ~Context of children (already disposed, no-op)
}

auto Context::is_disposed() const noexcept -> bool { return disposed_; }

} // namespace taipan::harness
