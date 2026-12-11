#include "exchange/server/web/http_server.hpp"

#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>
#include <utility>

namespace exchange::server::web {

namespace http = boost::beast::http;

namespace {

std::string mime_type(const std::string& path) {
    const auto dot = path.rfind('.');
    const std::string ext = dot == std::string::npos ? "" : path.substr(dot);
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".json") return "application/json";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".ico") return "image/x-icon";
    return "application/octet-stream";
}

// A conservative path gate for the static bundle: absolute, no traversal, no
// percent-escapes (nothing in web/ needs them), no backslashes.
bool safe_path(const std::string& target) {
    if (target.empty() || target.front() != '/') return false;
    if (target.find("..") != std::string::npos) return false;
    if (target.find('%') != std::string::npos) return false;
    if (target.find('\\') != std::string::npos) return false;
    return true;
}

std::string bearer_token(const http::request<http::string_body>& req) {
    const auto it = req.find(http::field::authorization);
    if (it == req.end()) return "";
    const std::string value(it->value());
    constexpr const char* kPrefix = "Bearer ";
    if (value.rfind(kPrefix, 0) != 0) return "";
    return value.substr(7);
}

}  // namespace

// One HTTP/1.1 connection: read a request, answer it synchronously (API
// handlers may block briefly on the orchestrator), write, repeat while
// keep-alive. No handler ever writes to this socket from another thread, so
// the connection needs no queue -- the io thread owns it end to end.
class HttpConnection : public std::enable_shared_from_this<HttpConnection> {
public:
    HttpConnection(HttpTcpStream stream, const HttpServerConfig& config, PlayApi& api)
        : stream_(std::move(stream)), config_(config), api_(api) {}

    void start() { do_read(); }

private:
    void do_read() {
        request_ = {};
        auto self = shared_from_this();
        http::async_read(stream_, buffer_, request_,
                         [self](boost::beast::error_code ec, std::size_t) {
                             if (ec) {
                                 self->close();
                                 return;
                             }
                             self->respond();
                         });
    }

    void respond() {
        auto response = std::make_shared<http::response<http::string_body>>(handle(request_));
        response->prepare_payload();
        auto self = shared_from_this();
        http::async_write(stream_, *response,
                          [self, response](boost::beast::error_code ec, std::size_t) {
                              if (ec || response->need_eof()) {
                                  self->close();
                                  return;
                              }
                              self->do_read();
                          });
    }

    http::response<http::string_body> handle(const http::request<http::string_body>& req) {
        std::string target(req.target());
        const auto query = target.find('?');
        if (query != std::string::npos) target.resize(query);

        if (target.rfind("/api/", 0) == 0) {
            return api_response(req, target);
        }
        if (req.method() == http::verb::get || req.method() == http::verb::head) {
            return static_response(req, target);
        }
        return plain_response(req, http::status::method_not_allowed, "method not allowed");
    }

    http::response<http::string_body> api_response(const http::request<http::string_body>& req,
                                                   const std::string& target) {
        nlohmann::json body = nlohmann::json::object();
        if (!req.body().empty()) {
            body = nlohmann::json::parse(req.body(), nullptr, /*allow_exceptions=*/false);
            if (body.is_discarded()) {
                return json_response(req, ApiResponse{400, {{"error", "malformed_json"}}});
            }
        }
        const std::string token = bearer_token(req);
        const bool post = req.method() == http::verb::post;

        ApiResponse api;
        if (target == "/api/register" && post) {
            api = api_.register_user(body);
        } else if (target == "/api/login" && post) {
            api = api_.login(body);
        } else if (target == "/api/state" && req.method() == http::verb::get) {
            api = api_.state(token);
        } else if (target == "/api/order" && post) {
            api = api_.submit_order(token, body);
        } else if (target == "/api/cancel" && post) {
            api = api_.cancel_order(token, body);
        } else if (target == "/api/advance" && post) {
            api = api_.advance(token);
        } else {
            api = ApiResponse{404, {{"error", "unknown_endpoint"}}};
        }
        return json_response(req, api);
    }

    http::response<http::string_body> static_response(const http::request<http::string_body>& req,
                                                      const std::string& target) {
        if (config_.doc_root.empty() || !safe_path(target)) {
            return plain_response(req, http::status::not_found, "not found");
        }
        std::string relative = target == "/" ? "/play.html" : target;
        const std::filesystem::path path =
            std::filesystem::path(config_.doc_root) / relative.substr(1);
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            return plain_response(req, http::status::not_found, "not found");
        }
        std::ostringstream contents;
        contents << file.rdbuf();

        http::response<http::string_body> res{http::status::ok, req.version()};
        res.set(http::field::content_type, mime_type(path.string()));
        res.keep_alive(req.keep_alive());
        if (req.method() != http::verb::head) res.body() = contents.str();
        return res;
    }

    http::response<http::string_body> json_response(const http::request<http::string_body>& req,
                                                    const ApiResponse& api) {
        http::response<http::string_body> res{http::int_to_status(static_cast<unsigned>(api.status)),
                                              req.version()};
        res.set(http::field::content_type, "application/json");
        res.keep_alive(req.keep_alive());
        res.body() = api.body.dump();
        return res;
    }

    http::response<http::string_body> plain_response(const http::request<http::string_body>& req,
                                                     http::status status, const std::string& text) {
        http::response<http::string_body> res{status, req.version()};
        res.set(http::field::content_type, "text/plain; charset=utf-8");
        res.keep_alive(req.keep_alive());
        res.body() = text;
        return res;
    }

    void close() {
        boost::beast::error_code ec;
        stream_.socket().shutdown(boost::asio::ip::tcp::socket::shutdown_send, ec);
    }

    HttpTcpStream stream_;
    boost::beast::flat_buffer buffer_;
    http::request<http::string_body> request_;
    const HttpServerConfig& config_;
    PlayApi& api_;
};

HttpServer::HttpServer(HttpServerConfig config, PlayApi& api)
    : config_(std::move(config)),
      api_(api),
      work_guard_(boost::asio::make_work_guard(io_context_)),
      acceptor_(io_context_, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), config_.port)),
      accept_strand_(boost::asio::make_strand(io_context_.get_executor())) {}

HttpServer::~HttpServer() { stop(); }

void HttpServer::run() {
    do_accept();
    const std::size_t thread_count = config_.io_thread_count > 0 ? config_.io_thread_count : 1;
    for (std::size_t i = 1; i < thread_count; ++i) {
        io_threads_.emplace_back([this] { io_context_.run(); });
    }
    io_context_.run();  // this thread participates too; blocks until stop()
    for (auto& t : io_threads_) {
        if (t.joinable()) t.join();
    }
}

void HttpServer::do_accept() {
    acceptor_.async_accept(boost::asio::bind_executor(
        accept_strand_, [this](boost::beast::error_code ec, HttpTcpSocket socket) {
            if (ec) return;  // acceptor closed (stop() in progress) or transient
            std::make_shared<HttpConnection>(HttpTcpStream(std::move(socket)), config_, api_)->start();
            do_accept();
        }));
}

void HttpServer::stop() {
    std::call_once(stop_once_, [this] {
        // Same discipline as every acceptor in this codebase (D33): close()
        // runs on the accept strand, serialized against the re-arm.
        std::promise<void> closed;
        boost::asio::post(accept_strand_, [this, &closed] {
            boost::system::error_code ec;
            acceptor_.close(ec);
            closed.set_value();
        });
        closed.get_future().wait();
        // HTTP sessions are short-lived request/response cycles with no
        // cross-thread writers, so stopping the io_context (after any handler
        // currently running returns) is a clean teardown -- there is no
        // long-lived subscription state to unwind, unlike the WS stacks.
        io_context_.stop();
    });
}

}  // namespace exchange::server::web
