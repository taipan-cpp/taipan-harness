// SPDX-License-Identifier: MIT
// examples/realworld_mcp_server — reference MCP server over the RealWorld domain
// (Wave 3).
//
// Two modes:
//   (no args) / --stdio        NDJSON over std::cin / std::cout (StdioTransport)
//   --http <port>              live TCP server: taipan::http1::Http1Server binds
//                              127.0.0.1:<port>, every connection is fed into the
//                              taipan::core::Router, where StreamableHttpTransport
//                              serves POST /mcp + DELETE /mcp.
//
// Consumer TU: the P3394-annotated tool/prompt argument structs (reflection
// rungs come alive HERE, AGENTS.md §4), the realworld::core domain (InMemory
// repository adapters + use cases) from the connected taipan SDK is used AS-IS
// (no ../taipan sources are copied — INTENTS.md §1), and the three Wave-3
// registries (tools / resources / prompts) are wired into one mcp_server.

#include "taipan/mcp/json_rpc.hpp"
#include "taipan/mcp/stdio_transport.hpp"
#include "taipan/mcp/streamable_http_transport.hpp"
#include "taipan/mcp/tool_registry.hpp"
#include "taipan/mcp/resource_registry.hpp"
#include "taipan/mcp/prompt_registry.hpp"

#include "realworld/core/auth_token.hpp"
#include "realworld/core/dto.hpp"
#include "realworld/core/in_memory.hpp"
#include "realworld/core/slug.hpp"
#include "realworld/core/use_cases.hpp"

#include "taipan/http1/server.hpp"
#include "taipan/http2/server.hpp"
#include "taipan/web/router.hpp"
#include "taipan/codec/to_json.hpp"

#include <cstdlib>
#include <utility>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace taipan::mcp;

// --- MCP tool argument DTOs (namespace scope; P3394 Fail-Fast validation) ----

struct register_user_args {
    [[=taipan::openapi::min_length{3}, =taipan::openapi::max_length{64}]] std::string username;
    [[=taipan::openapi::min_length{1}]] std::string email;
    [[=taipan::openapi::min_length{1}]] std::string password;
};

struct create_article_args {
    [[=taipan::openapi::min_length{1}]] std::string author_token;
    [[=taipan::openapi::min_length{1}]] std::string title;
    std::string description;
    [[=taipan::openapi::min_length{1}]] std::string body;
    std::vector<std::string> tagList;
};

struct list_articles_args {
    // takes no arguments; empty reflected struct → "required":[]
};

struct favorite_article_args {
    [[=taipan::openapi::min_length{1}]] std::string slug;
};

// --- MCP prompt argument DTO (P2996/P3394, reflected `arguments` schema) -------

struct draft_article_prompt_args {
    [[=taipan::openapi::min_length{1}]] std::string topic;
    std::optional<std::string> tone;
    std::optional<std::string> language;
};

// --- registry ------------------------------------------------------------------
// The stateful InMemory adapters are owned here (shared_ptr) so the tools can
// drive a live scenario (register -> create -> list -> favorite) over one
// session; the same state is exposed by the `realworld://articles/feed`
// resource.

[[nodiscard]] static auto make_registry(std::shared_ptr<realworld::core::InMemoryUserRepository> users,
                                        std::shared_ptr<realworld::core::InMemoryArticleRepository> articles,
                                        std::shared_ptr<std::vector<realworld::core::Article>> feed) -> tool_registry
{
    tool_registry reg;

    reg.add_tool<register_user_args>(
        "register_user", "Register a RealWorld user (Fail-Fast on short username/email/password).",
        [users](const register_user_args& a) -> std::expected<std::string, std::string> {
            realworld::core::RegisterUserUseCase uc{users};
            auto r = uc.execute(realworld::core::dto::UserRegisterRequest{a.username, a.email, a.password});
            if (!r) return std::unexpected(std::string{"invalid params: "} + r.error().message);
            return taipan::codec::to_json(r->username.empty() ? r.value() : r.value());
        });

    reg.add_tool<create_article_args>(
        "create_article", "Create an article as the token-identified author.",
        [users, articles, feed](const create_article_args& a) -> std::expected<std::string, std::string> {
            realworld::core::CreateArticleUseCase uc{users, articles};
            realworld::core::dto::ArticleCreateRequest req{a.title, a.description, a.body, a.tagList};
            auto r = uc.execute(a.author_token, req);
            if (!r) return std::unexpected(std::string{"invalid params: "} + r.error().message);
            feed->push_back(realworld::core::Article{articles->next_id() - 1, r->slug, r->title, r->description,
                                                     r->body, r->tagList, 0});
            return taipan::codec::to_json(r.value());
        });

    reg.add_tool<list_articles_args>(
        "list_articles", "Return the current article feed as JSON.",
        [feed](const list_articles_args& /*a*/) -> std::expected<std::string, std::string> {
            std::string out = "[";
            bool first = true;
            for (const auto& article : *feed) {
                if (!first) out += ',';
                first = false;
                out += taipan::codec::to_json(
                    realworld::core::dto::ArticleResponse{article.slug, article.title, article.description,
                                                          article.body, article.tagList});
            }
            out += ']';
            return out;
        });

    reg.add_tool<favorite_article_args>(
        "favorite_article", "Mark an article as favorited (Fail-Fast if the slug is unknown).",
        [articles](const favorite_article_args& a) -> std::expected<std::string, std::string> {
            auto maybe = articles->find_by_slug(a.slug);
            if (!maybe) return std::unexpected(std::string{"invalid params: article not found"});
            return taipan::codec::to_json(
                realworld::core::dto::ArticleResponse{maybe->slug, maybe->title, maybe->description,
                                                      maybe->body, maybe->tagList});
        });

    return reg;
}

[[nodiscard]] static auto make_resources(std::shared_ptr<std::vector<realworld::core::Article>> feed,
                                         std::shared_ptr<realworld::core::InMemoryArticleRepository> articles)
    -> resource_registry
{
    resource_registry rr;

    rr.add_resource("realworld://articles/feed", "realworld.articles.feed", "Current article feed (JSON array).",
                    "application/json",
                    [feed](std::string_view /*uri*/) -> std::expected<std::string, mcp_error> {
                        std::string out = "[";
                        bool first = true;
                        for (const auto& article : *feed) {
                            if (!first) out += ',';
                            first = false;
                            out += taipan::codec::to_json(
                                realworld::core::dto::ArticleResponse{article.slug, article.title,
                                                                      article.description, article.body,
                                                                      article.tagList});
                        }
                        out += ']';
                        return out;
                    });

    rr.add_resource("realworld://docs/architecture", "realworld.docs.architecture",
                    "Description of the RealWorld MCP API surface.",
                    "text/markdown",
                    [](std::string_view /*uri*/) -> std::expected<std::string, mcp_error> {
                        return std::string{"# RealWorld MCP API\n\n"
                                           "Tools: register_user, create_article, list_articles, favorite_article.\n"
                                           "Resources: realworld://articles/feed (JSON), realworld://docs/architecture (this page).\n"
                                           "Prompts: draft_article_prompt.\n"};
                    });

    // URI-template resource: `{slug}` matches any non-empty path segment.
    rr.add_resource("realworld://articles/{slug}", "realworld.articles.by-slug", "One article by slug.",
                    "application/json",
                    [articles](std::string_view uri) -> std::expected<std::string, mcp_error> {
                        auto maybe = articles->find_by_slug(uri);
                        if (!maybe) return std::unexpected(mcp_error{-32602, std::string{"article not found: "} + std::string{uri}});
                        const auto& a = *maybe;
                        return taipan::codec::to_json(
                            realworld::core::dto::ArticleResponse{a.slug, a.title, a.description, a.body, a.tagList});
                    });

    return rr;
}

[[nodiscard]] static auto make_prompts() -> prompt_registry
{
    prompt_registry pr;
    pr.add_prompt<draft_article_prompt_args>(
        "draft_article_prompt", "Prompt template for drafting a RealWorld article about a topic.",
        [](const draft_article_prompt_args& a) -> std::expected<std::string, mcp_error> {
            std::string out = "Write a RealWorld article";
            if (a.language) out += " in " + *a.language;
            out += " about " + a.topic;
            if (a.tone) out += ", in a " + *a.tone + " tone";
            out += ".";
            return out;
        });
    return pr;
}

// --- stdio mode ----------------------------------------------------------------

[[nodiscard]] static auto run_stdio_mode(const mcp_server& srv) -> int
{
    stdio_transport tr;                       // std::cin / std::cout by default
    while (serve_one_line(srv, tr)) {
    }
    return EXIT_SUCCESS;
}

// --- streamable HTTP mode -------------------------------------------------------

[[nodiscard]] static auto run_http_mode(mcp_server srv, std::uint16_t port, bool use_http2) -> int
{
    taipan::core::Router router;
    streamable_http_transport transport{std::move(srv)};
    transport.attach(router);

    if (use_http2) {
        taipan::http2::Http2Server server{router};
        server.start(port);
        std::cout << "realworld_mcp_server: h2c streamable HTTP on 127.0.0.1:" << server.bound_port()
                  << " (POST /mcp, DELETE /mcp)\n" << std::flush;
        server.join();
    } else {
        taipan::http1::Http1Server server{router};
        server.start(port);
        std::cout << "realworld_mcp_server: streamable HTTP on 127.0.0.1:" << server.bound_port()
                  << " (POST /mcp, DELETE /mcp)\n" << std::flush;
        server.join();
    }
    return EXIT_SUCCESS;
}

// --- main ----------------------------------------------------------------------

[[nodiscard]] static auto parse_port(std::string_view text) -> std::optional<std::uint16_t>
{
    if (text.empty()) return std::nullopt;
    std::size_t pos = 0;
    const unsigned long long v = std::stoull(std::string{text}, &pos, 10);
    if (pos != text.size() || v > 65535) return std::nullopt;
    return static_cast<std::uint16_t>(v);
}

auto main(int argc, char* argv[]) -> int
{
    const std::span<char*> args{argv, static_cast<std::size_t>(argc)};
    bool use_http2 = false;
    std::optional<std::uint16_t> http_port;

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--stdio") {
            http_port.reset();                 // explicit stdio mode
        } else if (arg == "--http2") {
            use_http2 = true;
        } else if (arg == "--http" && i + 1 < args.size()) {
            http_port = parse_port(args[++i]);
        } else {
            std::cerr << "usage: realworld_mcp_server [--stdio] | [--http <port> [--http2]]\n";
            return EXIT_FAILURE;
        }
    }

    auto users = std::make_shared<realworld::core::InMemoryUserRepository>();
    auto articles = std::make_shared<realworld::core::InMemoryArticleRepository>();
    auto feed = std::make_shared<std::vector<realworld::core::Article>>();

    mcp_server srv{make_registry(users, articles, feed)};
    srv.attach(make_resources(feed, articles));
    srv.attach(make_prompts());

    if (http_port) {
        return run_http_mode(std::move(srv), *http_port, use_http2);
    }
    return run_stdio_mode(srv);
}
