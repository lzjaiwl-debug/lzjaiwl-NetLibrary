#pragma once
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <algorithm>
#include <sstream>
#include <cctype>
#include <stdexcept>
#include <cstdint>
#include <deque>

namespace NetLib {

// Parsed part for multipart/form-data
struct MultipartPart {
    std::unordered_map<std::string, std::string> headers;
    std::string name;          // Content-Disposition name
    std::string filename;      // optional
    std::string content_type;  // optional
    std::vector<char> data;
};

// Parsed HTTP request (only fields useful for POST handling)
struct HttpRequest {
    std::string method;
    std::string uri;
    std::string version;
    std::unordered_map<std::string, std::string> headers;
    std::string body; // raw body

    // convenience parsed forms
    std::unordered_map<std::string, std::string> form; // for application/x-www-form-urlencoded
    std::vector<MultipartPart> files;                  // for multipart/form-data
    std::unordered_map<std::string, std::string> trailers; // for HTTP/1.1 chunked trailers

    bool IsContentType(const char* s) const {
        auto it = headers.find("content-type");
        if (it == headers.end()) return false;
        std::string v = it->second;
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c){ return std::tolower(c); });
        return v.find(s) != std::string::npos;
    }
};

// Parsed HTTP response (basic fields)
struct HttpResponse {
    std::string version;
    int status_code = 0;
    std::string reason;
    std::unordered_map<std::string, std::string> headers;
    std::string body; // raw body
    std::unordered_map<std::string, std::string> trailers; // for HTTP/1.1 chunked trailers

    bool IsContentType(const char* s) const {
        auto it = headers.find("content-type");
        if (it == headers.end()) return false;
        std::string v = it->second;
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c){ return std::tolower(c); });
        return v.find(s) != std::string::npos;
    }
};

// Streaming HTTP parser/builder for requests and responses
class HttpPostParser {
public:
    HttpPostParser() : headers_parsed(false), content_length(0), chunked(false) {}

    // Append raw bytes received from socket (HTTP/1.x)
    void Append(const char* data, size_t len) {
        buffer.append(data, len);
        if (!headers_parsed) TryParseHeaders();
        if (headers_parsed) TryParseBody();
    }

    // HTTP/2 framing input (no HPACK). Use this when handling HTTP/2 connections.
    void AppendHttp2(const char* data, size_t len) {
        h2_buffer.insert(h2_buffer.end(), data, data + len);
        TryParseHttp2Preface();
        TryParseHttp2Frames();
    }

    // Returns true if a full message (request or response) has been parsed
    bool IsComplete() const { return ready_request || ready_response; }
    bool IsRequestComplete() const { return ready_request; }
    bool IsResponseComplete() const { return ready_response; }

    // HTTP/2 frames availability
    bool HasHttp2Frame() const { return !h2_frames.empty(); }

    struct Http2Frame {
        uint32_t length = 0; // 24-bit on wire
        uint8_t type = 0;
        uint8_t flags = 0;
        uint32_t stream_id = 0;
        std::vector<unsigned char> payload;
    };

    // Consume next HTTP/2 frame if available
    std::unique_ptr<Http2Frame> ConsumeHttp2Frame() {
        if (h2_frames.empty()) return nullptr;
        auto f = std::make_unique<Http2Frame>(std::move(h2_frames.front()));
        h2_frames.pop_front();
        return f;
    }

    // Consume parsed request. Returns nullptr if none ready.
    std::unique_ptr<HttpRequest> ConsumeRequest() {
        if (!ready_request) return nullptr;
        ready_request = false;
        auto r = std::move(request);
        request.reset();
        // remove consumed data from buffer (we keep tail if extra pipelined data exists)
        buffer.erase(0, buffer_pos);
        buffer_pos = 0;
        // reset parser state for next message
        ResetState();
        return r;
    }

    // Consume parsed response. Returns nullptr if none ready.
    std::unique_ptr<HttpResponse> ConsumeResponse() {
        if (!ready_response) return nullptr;
        ready_response = false;
        auto resp = std::move(response);
        response.reset();
        // remove consumed data from buffer (we keep tail if extra pipelined data exists)
        buffer.erase(0, buffer_pos);
        buffer_pos = 0;
        // reset parser state for next message
        ResetState();
        return resp;
    }

    // --------- Builders ---------
    // Build a raw HTTP/1.x request string from HttpRequest
    static std::string BuildRequest(const HttpRequest& req) {
        // Determine body (use existing body, or encode from form/files if available)
        std::string body = req.body;
        std::unordered_map<std::string, std::string> hdrs = req.headers; // copy to adjust

        auto lct = getHeaderLower(hdrs, "content-type");
        if (body.empty()) {
            if (lct.find("application/x-www-form-urlencoded") != std::string::npos && !req.form.empty()) {
                body = buildUrlEncoded(req.form);
            } else if (lct.find("multipart/form-data") != std::string::npos && (!req.form.empty() || !req.files.empty())) {
                // ensure boundary
                std::string boundary = extractBoundary(hdrs["content-type"]);
                if (boundary.empty()) {
                    boundary = makeBoundary();
                    hdrs["content-type"] = "multipart/form-data; boundary=" + boundary;
                }
                body = buildMultipart(boundary, req.form, req.files);
            }
        }

        bool use_chunked = false;
        auto te = getHeaderLower(hdrs, "transfer-encoding");
        if (!te.empty()) use_chunked = (te.find("chunked") != std::string::npos);

        if (!use_chunked) {
            hdrs["content-length"] = std::to_string(body.size());
            // remove TE if present
            auto it = hdrs.find("transfer-encoding"); if (it != hdrs.end()) hdrs.erase(it);
        } else {
            if (!req.trailers.empty()) {
                hdrs["trailer"] = joinTrailerNames(req.trailers);
            }
        }

        std::ostringstream out;
        std::string version = req.version.empty() ? std::string("HTTP/1.1") : req.version;
        out << (req.method.empty() ? "GET" : req.method) << ' ' << (req.uri.empty() ? "/" : req.uri) << ' ' << version << "\r\n";
        for (const auto& kv : hdrs) {
            out << kv.first << ": " << kv.second << "\r\n";
        }
        out << "\r\n";
        if (use_chunked) out << encodeChunked(body, req.trailers); else out << body;
        return out.str();
    }

    // Build a raw HTTP/1.x response string from HttpResponse
    static std::string BuildResponse(const HttpResponse& resp) {
        std::string body = resp.body;
        std::unordered_map<std::string, std::string> hdrs = resp.headers; // copy to adjust

        bool use_chunked = false;
        auto te = getHeaderLower(hdrs, "transfer-encoding");
        if (!te.empty()) use_chunked = (te.find("chunked") != std::string::npos);

        if (!use_chunked) {
            hdrs["content-length"] = std::to_string(body.size());
            auto it = hdrs.find("transfer-encoding"); if (it != hdrs.end()) hdrs.erase(it);
        } else {
            if (!resp.trailers.empty()) {
                hdrs["trailer"] = joinTrailerNames(resp.trailers);
            }
        }

        std::ostringstream out;
        std::string version = resp.version.empty() ? std::string("HTTP/1.1") : resp.version;
        int code = resp.status_code == 0 ? 200 : resp.status_code;
        std::string reason = resp.reason.empty() ? std::string("OK") : resp.reason;
        out << version << ' ' << code << ' ' << reason << "\r\n";
        for (const auto& kv : hdrs) {
            out << kv.first << ": " << kv.second << "\r\n";
        }
        out << "\r\n";
        if (use_chunked) out << encodeChunked(body, resp.trailers); else out << body;
        return out.str();
    }

    // Build HTTP/2 frame (payload should already be HPACK-encoded for HEADERS)
    static std::string BuildHttp2Frame(uint8_t type, uint8_t flags, uint32_t stream_id, const std::string& payload) {
        std::string out;
        out.resize(9);
        // length 24-bit
        uint32_t len = static_cast<uint32_t>(payload.size());
        out[0] = static_cast<char>((len >> 16) & 0xFF);
        out[1] = static_cast<char>((len >> 8) & 0xFF);
        out[2] = static_cast<char>((len) & 0xFF);
        out[3] = static_cast<char>(type);
        out[4] = static_cast<char>(flags);
        // stream id 31-bit
        uint32_t sid = stream_id & 0x7FFFFFFFu;
        out[5] = static_cast<char>((sid >> 24) & 0xFF);
        out[6] = static_cast<char>((sid >> 16) & 0xFF);
        out[7] = static_cast<char>((sid >> 8) & 0xFF);
        out[8] = static_cast<char>((sid) & 0xFF);
        out.append(payload);
        return out;
    }

    // Streaming multipart builder
    class MultipartStreamer {
    public:
        explicit MultipartStreamer(std::string boundary = makeBoundary()) : boundary_(std::move(boundary)) {}
        const std::string& Boundary() const { return boundary_; }

        // First call optional: not required to emit anything up-front
        std::string AddField(const std::string& name, const std::string& value) {
            std::ostringstream os;
            os << "--" << boundary_ << "\r\n";
            os << "Content-Disposition: form-data; name=\"" << name << "\"\r\n\r\n";
            os << value << "\r\n";
            return os.str();
        }

        std::string BeginFile(const std::string& name, const std::string& filename, const std::string& content_type = std::string(),
                               const std::unordered_map<std::string, std::string>& extra_headers = {}) {
            std::ostringstream os;
            os << "--" << boundary_ << "\r\n";
            os << "Content-Disposition: form-data; name=\"" << name << "\"; filename=\"" << filename << "\"\r\n";
            if (!content_type.empty()) os << "Content-Type: " << content_type << "\r\n";
            for (const auto& kv : extra_headers) os << kv.first << ": " << kv.second << "\r\n";
            os << "\r\n";
            return os.str();
        }

        std::string AppendFileData(const char* data, size_t len) {
            return std::string(data, data + len);
        }

        std::string EndFile() {
            return std::string("\r\n", 2);
        }

        std::string Finish() {
            std::ostringstream os;
            os << "--" << boundary_ << "--\r\n";
            return os.str();
        }
    private:
        std::string boundary_;
    };

private:
    std::string buffer;
    size_t buffer_pos = 0; // how many bytes consumed for current message
    bool headers_parsed;
    size_t content_length;
    bool chunked;
    bool ready_request = false;
    bool ready_response = false;
    std::unique_ptr<HttpRequest> request;
    std::unique_ptr<HttpResponse> response;

    // HTTP/2 state
    std::vector<char> h2_buffer;
    std::deque<Http2Frame> h2_frames;
    bool h2_preface_consumed = false;

    enum class ParseMode { Unknown, Request, Response };
    ParseMode mode = ParseMode::Unknown;

    static inline std::string toLowerTrim(const std::string& s) {
        std::string r = s;
        // trim
        auto l = r.find_first_not_of(" \t\r\n");
        auto e = r.find_last_not_of(" \t\r\n");
        if (l==std::string::npos) return "";
        r = r.substr(l, e-l+1);
        std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c){ return std::tolower(c); });
        return r;
    }

    static inline std::string trim(const std::string& s) {
        auto l = s.find_first_not_of(" \t\r\n");
        auto e = s.find_last_not_of(" \t\r\n");
        if (l==std::string::npos) return "";
        return s.substr(l, e-l+1);
    }

    static inline std::string toLower(const std::string& s) {
        std::string r = s;
        std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c){ return std::tolower(c); });
        return r;
    }

    static inline std::string getHeaderLower(const std::unordered_map<std::string, std::string>& hdrs, const std::string& key) {
        auto it = hdrs.find(key);
        if (it != hdrs.end()) return toLowerTrim(it->second);
        // try lower-case key too
        std::string lk = toLower(key);
        auto it2 = hdrs.find(lk);
        if (it2 != hdrs.end()) return toLowerTrim(it2->second);
        return {};
    }

    static std::string joinTrailerNames(const std::unordered_map<std::string, std::string>& trailers) {
        std::ostringstream os;
        bool first = true;
        for (const auto& kv : trailers) {
            if (!first) os << ", ";
            first = false;
            os << kv.first;
        }
        return os.str();
    }

    void ResetState() {
        headers_parsed = false;
        content_length = 0;
        chunked = false;
        mode = ParseMode::Unknown;
    }

    void TryParseHeaders() {
        // find header/body separator
        auto pos = buffer.find("\r\n\r\n");
        if (pos == std::string::npos) return;
        std::string header_block = buffer.substr(0, pos + 2); // keep last CRLF for easier processing
        std::istringstream hs(header_block);
        std::string line;
        if (!std::getline(hs, line)) return;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // parse start line (request or response)
        if (line.rfind("HTTP/", 0) == 0) {
            mode = ParseMode::Response;
            response = std::make_unique<HttpResponse>();
            std::istringstream start(line);
            start >> response->version >> response->status_code;
            std::getline(start, response->reason);
            if (!response->reason.empty() && response->reason.front() == ' ') response->reason.erase(0,1);
        } else {
            mode = ParseMode::Request;
            std::istringstream start(line);
            request = std::make_unique<HttpRequest>();
            request->method = line.substr(0, line.find(' '));
            request->uri = line.substr(line.find(' ') + 1, line.rfind(' ') - line.find(' ') - 1);
            request->version = line.substr(line.rfind(' ') + 1);
        }
        // parse headers
        while (std::getline(hs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) break;
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string name = toLowerTrim(line.substr(0, colon));
            std::string value = trim(line.substr(colon + 1));
            if (mode == ParseMode::Request) {
                request->headers[name] = value;
            } else if (mode == ParseMode::Response) {
                response->headers[name] = value;
            }
        }
        headers_parsed = true;
        buffer_pos = pos + 4; // body starts after CRLFCRLF
        // determine body handling
        const std::unordered_map<std::string, std::string>* hdrs = nullptr;
        if (mode == ParseMode::Request) hdrs = &request->headers; else hdrs = &response->headers;
        auto it = hdrs->find("content-length");
        if (it != hdrs->end()) {
            content_length = std::stoull(it->second);
            chunked = false;
        } else {
            // chunked?
            auto it2 = hdrs->find("transfer-encoding");
            if (it2 != hdrs->end()) {
                std::string v = toLowerTrim(it2->second);
                chunked = (v.find("chunked") != std::string::npos);
            } else {
                content_length = 0; // no body or unknown length (close-delimited not handled)
                chunked = false;
            }
        }
        // Special cases for responses with no body (1xx, 204, 304)
        if (mode == ParseMode::Response && !chunked && content_length == 0) {
            int sc = response->status_code;
            if ((sc >= 100 && sc < 200) || sc == 204 || sc == 304) {
                // finalize immediately
                FinalizeMessage();
            }
        }
        // attempt parse body immediately
    }

    void TryParseBody() {
        if (!headers_parsed) return;
        if (mode == ParseMode::Response && ready_response) return; // already finalized by header-only case
        if (mode == ParseMode::Request && ready_request) return;
        if (chunked) {
            // decode chunked data into body; keep tail for remaining streams
            size_t idx = buffer_pos;
            std::string decoded;
            while (true) {
                // read chunk-size line
                auto crlf = buffer.find("\r\n", idx);
                if (crlf == std::string::npos) return; // need more data
                std::string size_line = buffer.substr(idx, crlf - idx);
                // hex size may have extensions; extract until ';'
                auto semi = size_line.find(';');
                if (semi != std::string::npos) size_line = size_line.substr(0, semi);
                size_t chunk_size = 0;
                std::istringstream ss(size_line);
                ss >> std::hex >> chunk_size;
                // move to chunk data start
                idx = crlf + 2;
                if (buffer.size() < idx + chunk_size + 2) return; // wait for full chunk plus CRLF
                if (chunk_size > 0) decoded.append(buffer.data() + idx, chunk_size);
                idx += chunk_size;
                // expect CRLF after chunk
                if (buffer.substr(idx, 2) != "\r\n") return; // malformed or incomplete
                idx += 2;
                if (chunk_size == 0) {
                    // parse optional trailer headers until CRLFCRLF
                    size_t tcur = idx;
                    while (true) {
                        auto eol = buffer.find("\r\n", tcur);
                        if (eol == std::string::npos) return; // wait more
                        if (eol == tcur) { // empty line -> end of trailers
                            tcur += 2;
                            break;
                        }
                        std::string line = buffer.substr(tcur, eol - tcur);
                        auto colon = line.find(':');
                        if (colon != std::string::npos) {
                            std::string name = toLowerTrim(line.substr(0, colon));
                            std::string value = trim(line.substr(colon + 1));
                            if (mode == ParseMode::Request) request->trailers[name] = value; else response->trailers[name] = value;
                        }
                        tcur = eol + 2;
                    }
                    // end of chunks
                    if (mode == ParseMode::Request) {
                        request->body = std::move(decoded);
                    } else {
                        response->body = std::move(decoded);
                    }
                    buffer_pos = tcur; // consume up to end of trailers
                    FinalizeMessage();
                    return;
                }
            }
        } else {
            if (buffer.size() < buffer_pos + content_length) return;
            if (mode == ParseMode::Request) {
                request->body.assign(buffer.data() + buffer_pos, content_length);
            } else {
                response->body.assign(buffer.data() + buffer_pos, content_length);
            }
            buffer_pos += content_length;
            FinalizeMessage();
        }
    }

    static inline std::string percentDecode(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size()) {
                int hi = std::isdigit((unsigned char)s[i+1]) ? s[i+1]-'0' : (std::tolower(s[i+1]) - 'a' + 10);
                int lo = std::isdigit((unsigned char)s[i+2]) ? s[i+2]-'0' : (std::tolower(s[i+2]) - 'a' + 10);
                char c = static_cast<char>((hi<<4) | lo);
                out.push_back(c);
                i += 2;
            } else if (s[i] == '+') out.push_back(' ');
            else out.push_back(s[i]);
        }
        return out;
    }

    static inline std::string percentEncode(const std::string& s) {
        static const char* hex = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : s) {
            if (std::isalnum(c) || c=='-'||c=='_'||c=='.'||c=='~') out.push_back(c);
            else if (c == ' ') out.push_back('+');
            else { out.push_back('%'); out.push_back(hex[c>>4]); out.push_back(hex[c&0xF]); }
        }
        return out;
    }

    static std::string buildUrlEncoded(const std::unordered_map<std::string, std::string>& form) {
        std::ostringstream os;
        bool first = true;
        for (const auto& kv : form) {
            if (!first) os << '&';
            first = false;
            os << percentEncode(kv.first) << '=' << percentEncode(kv.second);
        }
        return os.str();
    }

    static inline std::string extractBoundary(const std::string& ct) {
        // ct like: multipart/form-data; boundary=----WebKitFormBoundary...
        auto i = ct.find("boundary=");
        if (i == std::string::npos) return {};
        std::string b = ct.substr(i + 9);
        // strip optional quotes
        if (!b.empty() && b.front() == '"') {
            if (b.size() >= 2 && b.back() == '"') b = b.substr(1, b.size()-2);
        }
        return b;
    }

    static std::string makeBoundary() {
        static unsigned long counter = 0;
        ++counter;
        std::ostringstream os;
        os << "----NetLibBoundary" << counter;
        return os.str();
    }

    static std::string buildMultipart(const std::string& boundary,
                                      const std::unordered_map<std::string, std::string>& form,
                                      const std::vector<MultipartPart>& files) {
        std::string dashb = "--" + boundary;
        std::ostringstream os;
        // form fields
        for (const auto& kv : form) {
            os << dashb << "\r\n";
            os << "Content-Disposition: form-data; name=\"" << kv.first << "\"\r\n\r\n";
            os << kv.second << "\r\n";
        }
        // files
        for (const auto& p : files) {
            os << dashb << "\r\n";
            os << "Content-Disposition: form-data; name=\"" << p.name << "\"";
            if (!p.filename.empty()) os << "; filename=\"" << p.filename << "\"";
            os << "\r\n";
            if (!p.content_type.empty()) os << "Content-Type: " << p.content_type << "\r\n";
            // extra headers
            for (const auto& kvh : p.headers) {
                if (toLower(kvh.first) == "content-disposition" || toLower(kvh.first) == "content-type") continue;
                os << kvh.first << ": " << kvh.second << "\r\n";
            }
            os << "\r\n";
            os.write(p.data.data(), static_cast<std::streamsize>(p.data.size()));
            os << "\r\n";
        }
        os << dashb << "--\r\n";
        return os.str();
    }

    static std::string encodeChunked(const std::string& data) {
        std::ostringstream os;
        // single-chunk encode (valid)
        os << std::hex << std::uppercase << data.size() << "\r\n";
        os << data << "\r\n";
        os << "0\r\n\r\n";
        return os.str();
    }

    static std::string encodeChunked(const std::string& data, const std::unordered_map<std::string, std::string>& trailers) {
        std::ostringstream os;
        os << std::hex << std::uppercase << data.size() << "\r\n";
        os << data << "\r\n";
        os << "0\r\n";
        for (const auto& kv : trailers) {
            os << kv.first << ": " << kv.second << "\r\n";
        }
        os << "\r\n";
        return os.str();
    }

    void ParseUrlEncodedForm() {
        std::string body = request->body;
        size_t pos = 0;
        while (pos < body.size()) {
            auto amp = body.find('&', pos);
            std::string pair = body.substr(pos, (amp==std::string::npos ? body.size() : amp) - pos);
            auto eq = pair.find('=');
            if (eq != std::string::npos) {
                std::string k = percentDecode(pair.substr(0, eq));
                std::string v = percentDecode(pair.substr(eq+1));
                request->form.emplace(std::move(k), std::move(v));
            } else {
                std::string k = percentDecode(pair);
                request->form.emplace(std::move(k), std::string());
            }
            if (amp==std::string::npos) break;
            pos = amp + 1;
        }
    }

    void ParseMultipart() {
        auto it = request->headers.find("content-type");
        if (it == request->headers.end()) return;
        std::string ct = it->second;
        std::string boundary = extractBoundary(ct);
        if (boundary.empty()) return;
        std::string dashb = "--" + boundary;
        std::string closeb = dashb + "--";
        size_t pos = 0;
        // body may start with CRLF; ensure correct search
        while (true) {
            auto bpos = request->body.find(dashb, pos);
            if (bpos == std::string::npos) break;
            bpos += dashb.size();
            if (request->body.substr(bpos, 2) == "--") break; // final boundary
            // skip optional CRLF after boundary
            if (request->body.substr(bpos, 2) == "\r\n") bpos += 2;
            // parse part headers
            auto hdrend = request->body.find("\r\n\r\n", bpos);
            if (hdrend == std::string::npos) break;
            std::string header_block = request->body.substr(bpos, hdrend - bpos);
            MultipartPart part;
            std::istringstream hs(header_block);
            std::string line;
            while (std::getline(hs, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                auto col = line.find(':');
                if (col == std::string::npos) continue;
                std::string name = toLowerTrim(line.substr(0, col));
                std::string value = trim(line.substr(col+1));
                part.headers[name] = value;
                if (name == "content-disposition") {
                    // parse name and filename
                    // e.g.: form-data; name="field1"; filename="a.txt"
                    std::string s = value;
                    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return std::tolower(c); });
                    // simple parser: look for name="..." and filename="..."
                    auto npos = value.find("name=");
                    if (npos != std::string::npos) {
                        auto start = value.find('\"', npos);
                        if (start != std::string::npos) {
                            auto end = value.find('\"', start+1);
                            if (end != std::string::npos) part.name = value.substr(start+1, end-start-1);
                        }
                    }
                    auto fpos = value.find("filename=");
                    if (fpos != std::string::npos) {
                        auto start = value.find('\"', fpos);
                        if (start != std::string::npos) {
                            auto end = value.find('\"', start+1);
                            if (end != std::string::npos) part.filename = value.substr(start+1, end-start-1);
                        }
                    }
                } else if (name == "content-type") {
                    part.content_type = value;
                }
            }
            // data starts after hdrend+4, until next boundary
            size_t data_start = hdrend + 4;
            auto nextb = request->body.find(dashb, data_start);
            if (nextb == std::string::npos) break;
            size_t data_end = nextb;
            // trim trailing CRLF
            if (data_end >= 2 && request->body.substr(data_end-2,2) == "\r\n") data_end -= 2;
            part.data.assign(request->body.begin() + data_start, request->body.begin() + data_end);
            // store
            if (!part.filename.empty()) {
                request->files.push_back(std::move(part));
            } else {
                // treat as simple form field
                std::string value(part.data.begin(), part.data.end());
                request->form.emplace(part.name, value);
            }
            pos = nextb;
        }
    }

    void FinalizeMessage() {
        if (mode == ParseMode::Request) {
            // parse body according to content-type if helpful
            auto it = request->headers.find("content-type");
            if (it != request->headers.end()) {
                std::string ct = it->second;
                std::string lct = toLowerTrim(ct);
                if (lct.find("application/x-www-form-urlencoded") != std::string::npos) {
                    ParseUrlEncodedForm();
                } else if (lct.find("multipart/form-data") != std::string::npos) {
                    ParseMultipart();
                }
                // else: leave body raw (e.g., application/json)
            }
            ready_request = true;
        } else if (mode == ParseMode::Response) {
            // leave body raw for response
            ready_response = true;
        }
    }

    void TryParseHttp2Preface() {
        static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        if (!h2_preface_consumed) {
            if (h2_buffer.size() < sizeof(preface) - 1) return;
            // if preface matches, consume it; otherwise assume server side (no preface) and continue
            if (std::equal(preface, preface + sizeof(preface) - 1, h2_buffer.begin())) {
                h2_buffer.erase(h2_buffer.begin(), h2_buffer.begin() + (sizeof(preface) - 1));
            }
            h2_preface_consumed = true;
        }
    }

    void TryParseHttp2Frames() {
        // parse as many complete frames as available
        while (true) {
            if (h2_buffer.size() < 9) return;
            // read header
            uint32_t len = ((static_cast<unsigned char>(h2_buffer[0]) << 16) |
                            (static_cast<unsigned char>(h2_buffer[1]) << 8) |
                            (static_cast<unsigned char>(h2_buffer[2])));
            if (h2_buffer.size() < 9u + len) return;
            Http2Frame f;
            f.length = len;
            f.type = static_cast<uint8_t>(h2_buffer[3]);
            f.flags = static_cast<uint8_t>(h2_buffer[4]);
            uint32_t sid = ((static_cast<unsigned char>(h2_buffer[5]) << 24) |
                            (static_cast<unsigned char>(h2_buffer[6]) << 16) |
                            (static_cast<unsigned char>(h2_buffer[7]) << 8) |
                            (static_cast<unsigned char>(h2_buffer[8])));
            f.stream_id = sid & 0x7FFFFFFFu;
            if (len) f.payload.assign(h2_buffer.begin() + 9, h2_buffer.begin() + 9 + len);
            // erase from buffer
            h2_buffer.erase(h2_buffer.begin(), h2_buffer.begin() + 9 + len);
            h2_frames.push_back(std::move(f));
        }
    }
};

} // namespace NetLib
