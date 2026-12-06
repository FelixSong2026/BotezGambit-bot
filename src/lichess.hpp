#pragma once

#include <curl/curl.h>

#include <functional>
#include <stdexcept>
#include <string>

namespace lichess {

struct Response {
    long status = 0;
    std::string body;
};

struct StreamResult {
    CURLcode code = CURLE_OK;
    long status = 0;
    bool stopped = false;
    std::string error;
};

class Client {
public:
    explicit Client(std::string token) : token_(std::move(token)) {}

    Response request(const std::string& method, const std::string& path) const {
        struct curl_slist* headers = make_headers("application/json");
        CURL* handle = curl_easy_init();
        if (!handle) {
            curl_slist_free_all(headers);
            throw std::runtime_error("could not initialize Lichess HTTP request");
        }

        Response response;
        const auto url = std::string("https://lichess.org") + path;
        curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(handle, CURLOPT_USERAGENT, "BotezGambit-bot/1.0");
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, append_response);
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, &response.body);
        curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(handle, CURLOPT_TIMEOUT, 30L);
        if (method == "POST") {
            curl_easy_setopt(handle, CURLOPT_POST, 1L);
            curl_easy_setopt(handle, CURLOPT_POSTFIELDS, "");
        } else if (method != "GET") {
            curl_slist_free_all(headers);
            curl_easy_cleanup(handle);
            throw std::runtime_error("unsupported Lichess HTTP method");
        }

        const CURLcode result = curl_easy_perform(handle);
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &response.status);
        curl_slist_free_all(headers);
        curl_easy_cleanup(handle);
        if (result != CURLE_OK) {
            throw std::runtime_error(std::string("Lichess request failed: ") +
                                     curl_easy_strerror(result));
        }
        if (response.status < 200 || response.status >= 300) {
            throw std::runtime_error("Lichess returned HTTP " +
                                     std::to_string(response.status) + ": " +
                                     response.body);
        }
        return response;
    }

    StreamResult stream(const std::string& path,
                        const std::function<bool(const std::string&)>& on_line,
                        const std::function<bool()>& should_stop) const {
        struct curl_slist* headers = make_headers("application/x-ndjson");
        CURL* handle = curl_easy_init();
        if (!handle) {
            curl_slist_free_all(headers);
            throw std::runtime_error("could not initialize Lichess stream");
        }

        StreamContext context{on_line};
        const auto url = std::string("https://lichess.org") + path;
        curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(handle, CURLOPT_USERAGENT, "BotezGambit-bot/1.0");
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, stream_data);
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, &context);
        curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, progress);
        ProgressContext progress_context{&should_stop};
        curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &progress_context);
        curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);

        StreamResult result;
        result.code = curl_easy_perform(handle);
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result.status);
        if (!context.buffer.empty() && !context.stopped && context.error.empty()) {
            dispatch(context, context.buffer);
        }
        result.stopped = context.stopped;
        result.error = context.error;
        curl_slist_free_all(headers);
        curl_easy_cleanup(handle);
        return result;
    }

private:
    struct StreamContext {
        explicit StreamContext(const std::function<bool(const std::string&)>& callback)
            : on_line(callback) {}
        const std::function<bool(const std::string&)>& on_line;
        std::string buffer;
        std::string error;
        bool stopped = false;
    };

    struct ProgressContext {
        const std::function<bool()>* should_stop;
    };

    static size_t append_response(char* data, size_t size, size_t count, void* context) {
        const size_t bytes = size * count;
        try {
            static_cast<std::string*>(context)->append(data, bytes);
            return bytes;
        } catch (...) {
            return 0;
        }
    }

    static bool dispatch(StreamContext& context, const std::string& line) {
        if (line.empty()) {
            return true;
        }
        try {
            context.stopped = !context.on_line(line);
            return !context.stopped;
        } catch (const std::exception& error) {
            context.error = error.what();
            return false;
        } catch (...) {
            context.error = "unknown error while processing Lichess stream";
            return false;
        }
    }

    static size_t stream_data(char* data, size_t size, size_t count, void* opaque) {
        auto& context = *static_cast<StreamContext*>(opaque);
        const size_t bytes = size * count;
        try {
            context.buffer.append(data, bytes);
            std::size_t newline;
            while ((newline = context.buffer.find('\n')) != std::string::npos) {
                const auto line = context.buffer.substr(0, newline);
                context.buffer.erase(0, newline + 1);
                if (!dispatch(context, line)) {
                    return 0;
                }
            }
            return bytes;
        } catch (const std::exception& error) {
            context.error = error.what();
            return 0;
        } catch (...) {
            context.error = "unknown error while buffering Lichess stream";
            return 0;
        }
    }

    static int progress(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        const auto& context = *static_cast<ProgressContext*>(opaque);
        return (*context.should_stop)() ? 1 : 0;
    }

    struct curl_slist* make_headers(const std::string& accept) const {
        struct curl_slist* headers = nullptr;
        const auto authorization = std::string("Authorization: Bearer ") + token_;
        headers = curl_slist_append(headers, authorization.c_str());
        if (!headers) {
            throw std::runtime_error("could not allocate Lichess request headers");
        }
        const auto accept_header = std::string("Accept: ") + accept;
        struct curl_slist* updated = curl_slist_append(headers, accept_header.c_str());
        if (!updated) {
            curl_slist_free_all(headers);
            throw std::runtime_error("could not allocate Lichess request headers");
        }
        headers = updated;
        return headers;
    }

    std::string token_;
};

}  // namespace lichess
