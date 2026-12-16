// HTTP + WebSocket server. Runs on Crow's own worker threads and never touches
// game objects directly: every request is handed to api::Dispatch, which runs
// it on the game's main thread.
#include "Api.h"
#include "WebUi.h"

#include <crow.h>
#include <spdlog/spdlog.h>

#include <future>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace server
{
	namespace
	{
		std::unique_ptr<crow::SimpleApp> g_app;
		std::future<void>                g_runner;

		std::mutex                                     g_wsLock;
		std::unordered_set<crow::websocket::connection*> g_wsClients;

		bool ConstantTimeEquals(std::string_view a, std::string_view b)
		{
			if (a.size() != b.size()) {
				return false;
			}
			unsigned char diff = 0;
			for (std::size_t i = 0; i < a.size(); ++i) {
				diff |= static_cast<unsigned char>(a[i] ^ b[i]);
			}
			return diff == 0;
		}

		bool Authorized(const crow::request& a_req)
		{
			const auto& token = GetConfig().token;
			auto        header = a_req.get_header_value("Authorization");
			constexpr std::string_view bearer = "Bearer ";
			if (header.starts_with(bearer)) {
				return ConstantTimeEquals(std::string_view(header).substr(bearer.size()), token);
			}
			if (auto key = a_req.get_header_value("X-API-Key"); !key.empty()) {
				return ConstantTimeEquals(key, token);
			}
			// Browsers cannot set headers on WebSocket upgrades, so allow ?token=.
			if (const char* q = a_req.url_params.get("token")) {
				return ConstantTimeEquals(q, token);
			}
			return false;
		}

		crow::response JsonResponse(int a_status, const nlohmann::json& a_body)
		{
			crow::response res(a_status);
			res.set_header("Content-Type", "application/json");
			res.set_header("Access-Control-Allow-Origin", "*");
			res.body = a_body.is_null() ? std::string{} : a_body.dump();
			return res;
		}

		crow::response Handle(const crow::request& a_req)
		{
			if (a_req.method == crow::HTTPMethod::Options) {
				crow::response res(204);
				res.set_header("Access-Control-Allow-Origin", "*");
				res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS");
				res.set_header("Access-Control-Allow-Headers", "Authorization, Content-Type, X-API-Key");
				return res;
			}

			if (!Authorized(a_req)) {
				return JsonResponse(401, { { "error", "missing or invalid token" } });
			}

			nlohmann::json query = nlohmann::json::object();
			for (const auto& key : a_req.url_params.keys()) {
				if (key != "token") {
					query[key] = a_req.url_params.get(key);
				}
			}

			nlohmann::json body = nlohmann::json::object();
			if (!a_req.body.empty()) {
				body = nlohmann::json::parse(a_req.body, nullptr, false);
				if (body.is_discarded()) {
					return JsonResponse(400, { { "error", "request body is not valid JSON" } });
				}
			}

			try {
				auto r = api::Dispatch(crow::method_name(a_req.method), a_req.url, query, body);
				return JsonResponse(r.status, r.body);
			} catch (const std::exception& e) {
				spdlog::error("Server: unhandled error for {} {}: {}", crow::method_name(a_req.method), a_req.url, e.what());
				return JsonResponse(500, { { "error", e.what() } });
			}
		}
	}

	void Start()
	{
		const auto& cfg = GetConfig();

		crow::logger::setLogLevel(crow::LogLevel::Warning);
		g_app = std::make_unique<crow::SimpleApp>();
		auto& app = *g_app;

		CROW_WEBSOCKET_ROUTE(app, "/api/v1/events")
			.onaccept([](const crow::request& a_req, void**) {
				return Authorized(a_req);
			})
			.onopen([](crow::websocket::connection& a_conn) {
				{
					std::scoped_lock l{ g_wsLock };
					g_wsClients.insert(&a_conn);
				}
				a_conn.send_text(nlohmann::json{ { "type", "hello" }, { "api", "SkyrimAPI" }, { "version", 1 } }.dump());
			})
			.onclose([](crow::websocket::connection& a_conn, const std::string&, auto&&...) {
				std::scoped_lock l{ g_wsLock };
				g_wsClients.erase(&a_conn);
			})
			.onmessage([](crow::websocket::connection& a_conn, const std::string& a_data, bool a_isBinary) {
				// Lightweight keepalive; commands go over HTTP.
				if (!a_isBinary && a_data == "ping") {
					a_conn.send_text(R"({"type":"pong"})");
				}
			});

		// Test page. Unauthenticated on purpose: it holds no secrets and asks for the token.
		CROW_ROUTE(app, "/")
		([] {
			crow::response res(200, std::string(reinterpret_cast<const char*>(kIndexHtml), kIndexHtmlSize));
			res.set_header("Content-Type", "text/html; charset=utf-8");
			res.set_header("Cache-Control", "no-cache");
			return res;
		});

		CROW_CATCHALL_ROUTE(app)
		(Handle);

		app.bindaddr(cfg.bindAddress).port(cfg.port).concurrency(4);
		g_runner = app.run_async();
		spdlog::info("Server: listening on http://{}:{}/ (test page at /, API at /api/v1, events at /api/v1/events)", cfg.bindAddress, cfg.port);
	}

	void Stop()
	{
		if (g_app) {
			g_app->stop();
		}
	}

	void Broadcast(const nlohmann::json& a_event)
	{
		std::string msg;
		{
			std::scoped_lock l{ g_wsLock };
			if (g_wsClients.empty()) {
				return;
			}
			msg = a_event.dump();
			for (auto* conn : g_wsClients) {
				conn->send_text(msg);  // queued onto the connection's io thread
			}
		}
	}
}
