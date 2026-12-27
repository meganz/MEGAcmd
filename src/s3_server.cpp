/**
 * (c) 2013 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of MEGAcmd.
 *
 * MEGAcmd is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */

#include "s3_server.h"

#include <uv.h>
#include <http_parser/http_parser.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>

#include "megacmdlogger.h"
#include "s3_policy.h"

namespace fs = std::filesystem;

namespace megacmd::s3 {

namespace {

constexpr size_t MAX_BUFFERED = 1024 * 1024; // per connection and direction
constexpr uint64_t MAX_PUT_SIZE = 5ull * 1024 * 1024 * 1024;
constexpr size_t MAX_XML_BODY = 4 * 1024 * 1024;
constexpr size_t MAX_USER_METADATA = 2 * 1024;
constexpr uint64_t MAX_DRAINED = 64 * 1024 * 1024;
constexpr int MAX_PART_NUMBER = 10000;
constexpr std::ptrdiff_t MAX_UPLOADS = 1000; // in progress
constexpr const char* XML_HEADER = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
const std::string OWNER = "<Owner><ID>megacmd</ID><DisplayName>megacmd</DisplayName></Owner>";
constexpr const char* XMLNS = " xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"";

int64_t now()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool startsWith(const std::string& s, const std::string& prefix)
{
    return s.compare(0, prefix.size(), prefix) == 0;
}

const char* reason(int status)
{
    switch (status)
    {
        case 200: return "OK";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 416: return "Range Not Satisfiable";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        case 507: return "Insufficient Storage";
        default: return "Internal Server Error";
    }
}

// The connection is gone, or cannot be used any more: there is nobody to report an error to
struct ConnectionLost : std::exception {};

class SpoolFile
{
    fs::path mPath;

public:
    explicit SpoolFile(const fs::path& dir)
        : mPath(dir / ("s3-" + randomString(24, "abcdefghijklmnopqrstuvwxyz0123456789"))) {}
    ~SpoolFile()
    {
        std::error_code ec;
        fs::remove(mPath, ec);
    }
    SpoolFile(const SpoolFile&) = delete;
    SpoolFile& operator=(const SpoolFile&) = delete;
    const fs::path& path() const { return mPath; }
};

void checkSpool(const std::ios& stream)
{
    if (!stream)
    {
        throw S3Error(507, "InsufficientStorage", "The server could not write to its temporary folder");
    }
}

// ---------------------------------------------------------------- sockets

// Bridges the libuv thread, which owns the socket, and the worker thread, which blocks on it
struct Connection : std::enable_shared_from_this<Connection>
{
    uv_tcp_t mTcp{}; // libuv thread only
    std::shared_ptr<Connection> mSelf; // alive while libuv holds the handle
    class Transport* mTransport = nullptr;

    std::mutex mMutex;
    std::condition_variable mCv;
    std::deque<std::string> mIn;
    std::deque<std::string> mOut;
    size_t mInBytes = 0;
    size_t mOutBytes = 0; // queued or being written
    bool mPaused = false;
    bool mEof = false; // the peer will not send any more
    bool mClosed = false; // no more I/O is possible
    bool mCloseRequested = false; // once everything has been written
};

struct WriteRequest
{
    uv_write_t mReq{};
    std::string mData;
    std::shared_ptr<Connection> mConnection;
};

class Transport
{
public:
    using Handler = std::function<void(std::shared_ptr<Connection>)>;

    Transport(size_t maxConnections, Handler handler) : mMaxConnections(maxConnections), mHandler(std::move(handler)) {}
    ~Transport() { stop(); }

    bool start(bool localOnly, int port, std::string& error)
    {
        int rc = uv_loop_init(&mLoop);
        if (rc)
        {
            error = uv_strerror(rc);
            return false;
        }
        mLoop.data = this;
        uv_async_init(&mLoop, &mAsync, [](uv_async_t* a) { static_cast<Transport*>(a->data)->onWake(); });
        mAsync.data = this;
        uv_tcp_init(&mLoop, &mListener);
        mListener.data = this;

        sockaddr_in address;
        uv_ip4_addr(localOnly ? "127.0.0.1" : "0.0.0.0", port, &address);
        rc = uv_tcp_bind(&mListener, reinterpret_cast<const sockaddr*>(&address), 0);
        if (!rc)
        {
            rc = uv_listen(reinterpret_cast<uv_stream_t*>(&mListener), 128, [](uv_stream_t* s, int status) {
                if (!status)
                {
                    static_cast<Transport*>(s->data)->onAccept();
                }
            });
        }
        if (rc)
        {
            error = uv_strerror(rc);
            uv_close(reinterpret_cast<uv_handle_t*>(&mAsync), nullptr);
            uv_close(reinterpret_cast<uv_handle_t*>(&mListener), nullptr);
            uv_run(&mLoop, UV_RUN_DEFAULT);
            uv_loop_close(&mLoop);
            return false;
        }
        int len = sizeof(address);
        uv_tcp_getsockname(&mListener, reinterpret_cast<sockaddr*>(&address), &len);
        mPort = ntohs(address.sin_port);

        mStopping = false;
        mThread = std::thread([this] { uv_run(&mLoop, UV_RUN_DEFAULT); });
        return true;
    }

    void stop()
    {
        if (!mThread.joinable())
        {
            return;
        }
        mStopping = true;
        uv_async_send(&mAsync);
        {
            // The workers use mAsync, so the loop only ends after the last one
            std::unique_lock<std::mutex> lock(mMutex);
            mWorkersCv.wait(lock, [this] { return mWorkers == 0; });
            mWorkersDone = true;
        }
        uv_async_send(&mAsync);
        mThread.join();
        uv_loop_close(&mLoop);
    }

    int port() const { return mPort; }

    // To be called from the worker threads:

    // Empty at the end of the stream, or if nothing arrives in time
    std::string read(Connection& c, int timeoutSeconds)
    {
        std::unique_lock<std::mutex> lock(c.mMutex);
        c.mCv.wait_for(lock, std::chrono::seconds(timeoutSeconds), [&c] { return !c.mIn.empty() || c.mEof || c.mClosed; });
        if (c.mIn.empty())
        {
            return {};
        }
        std::string data = std::move(c.mIn.front());
        c.mIn.pop_front();
        c.mInBytes -= data.size();
        const bool resume = c.mPaused && c.mInBytes < MAX_BUFFERED / 2;
        lock.unlock();
        if (resume)
        {
            wake(c);
        }
        return data;
    }

    void write(Connection& c, std::string data, int timeoutSeconds)
    {
        if (data.empty())
        {
            return;
        }
        {
            std::unique_lock<std::mutex> lock(c.mMutex);
            if (!c.mCv.wait_for(lock, std::chrono::seconds(timeoutSeconds), [&c] { return c.mOutBytes < MAX_BUFFERED || c.mClosed; })
                || c.mClosed)
            {
                throw ConnectionLost();
            }
            c.mOutBytes += data.size();
            c.mOut.push_back(std::move(data));
        }
        wake(c);
    }

private:
    void wake(Connection& c)
    {
        {
            std::lock_guard<std::mutex> g(mMutex);
            mDirty.push_back(c.shared_from_this());
        }
        uv_async_send(&mAsync);
    }

    void onAccept()
    {
        auto c = std::make_shared<Connection>();
        c->mTransport = this;
        uv_tcp_init(&mLoop, &c->mTcp);
        c->mTcp.data = c.get();
        c->mSelf = c;
        const bool accepted = !uv_accept(reinterpret_cast<uv_stream_t*>(&mListener), reinterpret_cast<uv_stream_t*>(&c->mTcp));
        bool full, admitted;
        {
            std::lock_guard<std::mutex> g(mMutex);
            full = mWorkers >= mMaxConnections;
            admitted = accepted && !full && !mStopping; // decided once: stop() waits for those counted
            mWorkers += admitted ? 1 : 0;
        }
        if (!admitted)
        {
            LOG_warn << "S3: connection rejected" << (full ? ": too many of them" : "");
            close(*c);
            return;
        }
        uv_tcp_nodelay(&c->mTcp, 1);
        mConnections.push_back(c);
        startReading(*c);
        const auto work = [this, c] {
            mHandler(c);
            {
                std::lock_guard<std::mutex> g(c->mMutex);
                c->mCloseRequested = true;
            }
            std::lock_guard<std::mutex> g(mMutex);
            mDirty.push_back(c);
            uv_async_send(&mAsync);
            --mWorkers;
            mWorkersCv.notify_all();
        };
        try
        {
            std::thread(work).detach();
        }
        catch (const std::system_error&)
        {
            LOG_err << "S3: connection rejected: there are no threads available";
            close(*c);
            std::lock_guard<std::mutex> g(mMutex);
            --mWorkers;
            mWorkersCv.notify_all();
        }
    }

    void startReading(Connection& c)
    {
        uv_read_start(reinterpret_cast<uv_stream_t*>(&c.mTcp),
            [](uv_handle_t*, size_t, uv_buf_t* buf) {
                *buf = uv_buf_init(new char[65536], 65536);
            },
            [](uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
                Connection& conn = *static_cast<Connection*>(s->data);
                {
                    std::lock_guard<std::mutex> g(conn.mMutex);
                    if (n > 0)
                    {
                        conn.mIn.emplace_back(buf->base, static_cast<size_t>(n));
                        conn.mInBytes += static_cast<size_t>(n);
                        if (conn.mInBytes >= MAX_BUFFERED)
                        {
                            conn.mPaused = true;
                            uv_read_stop(s);
                        }
                    }
                    else if (n < 0)
                    {
                        conn.mEof = true;
                        uv_read_stop(s);
                    }
                }
                delete[] buf->base;
                conn.mCv.notify_all();
                if (n < 0 && n != UV_EOF)
                {
                    conn.mTransport->close(conn);
                }
            });
    }

    void close(Connection& c)
    {
        {
            std::lock_guard<std::mutex> g(c.mMutex);
            c.mClosed = true;
        }
        c.mCv.notify_all();
        auto* handle = reinterpret_cast<uv_handle_t*>(&c.mTcp);
        if (!uv_is_closing(handle))
        {
            uv_close(handle, [](uv_handle_t* h) {
                Connection* conn = static_cast<Connection*>(h->data);
                auto& all = conn->mTransport->mConnections;
                all.erase(std::remove_if(all.begin(), all.end(), [conn](const auto& p) { return p.get() == conn; }), all.end());
                auto last = std::move(conn->mSelf);
            });
        }
    }

    void onWake()
    {
        std::vector<std::shared_ptr<Connection>> dirty;
        bool workersDone;
        {
            std::lock_guard<std::mutex> g(mMutex);
            dirty.swap(mDirty);
            workersDone = mWorkersDone;
        }
        for (const auto& c : dirty)
        {
            service(c);
        }
        if (mStopping)
        {
            auto* listener = reinterpret_cast<uv_handle_t*>(&mListener);
            if (!uv_is_closing(listener))
            {
                uv_close(listener, nullptr);
            }
            for (const auto& c : std::vector<std::shared_ptr<Connection>>(mConnections))
            {
                close(*c);
            }
            if (workersDone)
            {
                uv_close(reinterpret_cast<uv_handle_t*>(&mAsync), nullptr);
            }
        }
    }

    void service(const std::shared_ptr<Connection>& c)
    {
        if (uv_is_closing(reinterpret_cast<uv_handle_t*>(&c->mTcp)))
        {
            return;
        }
        std::deque<std::string> out;
        bool resume = false, finished;
        {
            std::lock_guard<std::mutex> g(c->mMutex);
            out.swap(c->mOut);
            if (c->mPaused && !c->mEof && c->mInBytes < MAX_BUFFERED / 2)
            {
                c->mPaused = false;
                resume = true;
            }
            finished = c->mCloseRequested && c->mOutBytes == 0;
        }
        if (resume)
        {
            startReading(*c);
        }
        for (auto& data : out)
        {
            auto* w = new WriteRequest;
            w->mData = std::move(data);
            w->mConnection = c;
            w->mReq.data = w;
            const uv_buf_t buf = uv_buf_init(&w->mData[0], static_cast<unsigned>(w->mData.size()));
            const int rc = uv_write(&w->mReq, reinterpret_cast<uv_stream_t*>(&c->mTcp), &buf, 1, [](uv_write_t* req, int status) {
                std::unique_ptr<WriteRequest> done(static_cast<WriteRequest*>(req->data));
                done->mConnection->mTransport->onWritten(*done->mConnection, done->mData.size(), status);
            });
            if (rc)
            {
                delete w;
                close(*c);
                return;
            }
        }
        if (finished)
        {
            close(*c);
        }
    }

    void onWritten(Connection& c, size_t size, int status)
    {
        bool finished;
        {
            std::lock_guard<std::mutex> g(c.mMutex);
            c.mOutBytes -= size;
            finished = c.mCloseRequested && c.mOutBytes == 0;
        }
        c.mCv.notify_all();
        if (status)
        {
            close(c);
        }
        else if (finished)
        {
            close(c);
        }
    }

    const size_t mMaxConnections;
    Handler mHandler;
    uv_loop_t mLoop{};
    uv_async_t mAsync{};
    uv_tcp_t mListener{};
    int mPort = 0;
    std::thread mThread;
    std::atomic<bool> mStopping{false};
    std::vector<std::shared_ptr<Connection>> mConnections; // libuv thread only

    std::mutex mMutex;
    std::condition_variable mWorkersCv;
    std::vector<std::shared_ptr<Connection>> mDirty;
    size_t mWorkers = 0;
    bool mWorkersDone = false;
};

// ---------------------------------------------------------------- HTTP

class HttpRequest
{
public:
    HttpRequest(Transport& transport, Connection& connection, int timeout)
        : mTransport(transport), mConnection(connection), mTimeout(timeout)
    {
        http_parser_init(&mParser, HTTP_REQUEST);
        mParser.data = this;
    }

    // False if the connection ended, or stayed idle, without a new request
    bool readHeaders()
    {
        bool any = false;
        std::chrono::steady_clock::time_point deadline;
        while (!mHeadersComplete)
        {
            int timeout = mTimeout;
            if (any)
            {
                // For all of them, or sending a byte from time to time would keep the connection forever
                timeout = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now()).count());
                if (timeout <= 0)
                {
                    return false;
                }
            }
            const std::string data = mTransport.read(mConnection, timeout);
            if (data.empty())
            {
                if (any)
                {
                    LOG_debug << "S3: incomplete request";
                }
                return false;
            }
            if (!any)
            {
                any = true;
                deadline = std::chrono::steady_clock::now() + std::chrono::seconds(mTimeout);
            }
            parse(data);
        }
        return true;
    }

    // Empty once the body is complete
    std::string readBody()
    {
        while (mBody.empty() && !mComplete)
        {
            const std::string data = mTransport.read(mConnection, mTimeout);
            if (data.empty())
            {
                throw ConnectionLost();
            }
            parse(data);
        }
        return std::exchange(mBody, {});
    }

    bool bodyConsumed() const { return mComplete && mBody.empty(); }

    void discardBody(uint64_t maxSize, std::chrono::seconds maxTime)
    {
        const auto deadline = std::chrono::steady_clock::now() + maxTime;
        uint64_t discarded = 0;
        mBody.clear();
        while (!mComplete && mParser.http_errno == HPE_OK && discarded < maxSize && std::chrono::steady_clock::now() < deadline)
        {
            const std::string data = mTransport.read(mConnection, 2);
            if (data.empty())
            {
                return;
            }
            discarded += data.size();
            try
            {
                parse(data);
            }
            catch (const S3Error&)
            {
                return; // it has already been answered
            }
            mBody.clear();
        }
    }
    bool keepAlive() const { return mKeepAlive; }

    AuthRequest mAuth;
    std::optional<uint64_t> mContentLength;
    bool mChunkedTransfer = false;

    std::string header(const std::string& name) const
    {
        const auto it = mAuth.mHeaders.find(name);
        return it == mAuth.mHeaders.end() ? std::string() : it->second;
    }
    bool has(const std::string& name) const { return mAuth.mHeaders.count(name) > 0; }
    const std::string* query(const std::string& name) const
    {
        for (const auto& [k, v] : mAuth.mQuery)
        {
            if (k == name)
            {
                return &v;
            }
        }
        return nullptr;
    }
    std::string queryOr(const std::string& name, const std::string& def) const
    {
        const auto* v = query(name);
        return v ? *v : def;
    }

private:
    void parse(const std::string& data)
    {
        static const http_parser_settings settings = [] {
            http_parser_settings s;
            std::memset(&s, 0, sizeof(s));
            s.on_message_begin = [](http_parser* p) { return self(p).mComplete ? 1 : 0; }; // no pipelining
            s.on_url = [](http_parser* p, const char* at, size_t n) { self(p).mUrl.append(at, n); return 0; };
            s.on_header_field = [](http_parser* p, const char* at, size_t n) { self(p).onHeaderField(at, n); return 0; };
            s.on_header_value = [](http_parser* p, const char* at, size_t n) { self(p).onHeaderValue(at, n); return 0; };
            s.on_headers_complete = [](http_parser* p) { return self(p).onHeadersComplete(); };
            s.on_body = [](http_parser* p, const char* at, size_t n) { self(p).mBody.append(at, n); return 0; };
            s.on_message_complete = [](http_parser* p) { self(p).mComplete = true; return 0; };
            return s;
        }();
        const size_t parsed = http_parser_execute(&mParser, &settings, data.data(), data.size());
        if (mComplete && (parsed != data.size() || mParser.http_errno != HPE_OK))
        {
            mKeepAlive = false; // answer this request, and forget about whatever follows
        }
        else if (mParser.http_errno != HPE_OK || mParser.upgrade || mDuplicated)
        {
            throw S3Error(400, "BadRequest", "Malformed HTTP request");
        }
    }

    static HttpRequest& self(http_parser* p) { return *static_cast<HttpRequest*>(p->data); }

    void onHeaderValue(const char* at, size_t n)
    {
        if (!mHeadersComplete)
        {
            mInValue = true;
            mValue.append(at, n);
        }
    }

    void onHeaderField(const char* at, size_t n)
    {
        if (mHeadersComplete)
        {
            return; // HTTP trailers: they come after checking the signature, so they must not become headers
        }
        if (mInValue)
        {
            addHeader();
        }
        mField.append(at, n);
    }

    void addHeader()
    {
        std::transform(mField.begin(), mField.end(), mField.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        while (!mValue.empty() && (mValue.back() == ' ' || mValue.back() == '\t'))
        {
            mValue.pop_back();
        }
        auto [it, inserted] = mAuth.mHeaders.emplace(mField, mValue);
        if (!inserted)
        {
            if (mField == "host" || mField == "authorization" || mField == "content-length" || mField == "x-amz-content-sha256" || mField == "x-amz-date")
            {
                mDuplicated = true;
            }
            it->second += "," + mValue;
        }
        mField.clear();
        mValue.clear();
        mInValue = false;
    }

    int onHeadersComplete()
    {
        if (!mField.empty())
        {
            addHeader();
        }
        mHeadersComplete = true;
        mKeepAlive = http_should_keep_alive(&mParser) != 0;
        mAuth.mMethod = http_method_str(static_cast<http_method>(mParser.method));
        mChunkedTransfer = (mParser.flags & F_CHUNKED) != 0;
        if (has("transfer-encoding") && !mChunkedTransfer)
        {
            return -1; // the parser ignores others, such as "gzip, chunked", but a proxy may not
        }
        if (has("content-length"))
        {
            mContentLength = mParser.content_length == ULLONG_MAX ? 0 : mParser.content_length;
            if (mChunkedTransfer)
            {
                return -1; // request smuggling
            }
        }
        const size_t q = mUrl.find('?');
        mAuth.mRawPath = mUrl.substr(0, q);
        mRawQuery = q == std::string::npos ? "" : mUrl.substr(q + 1);
        return 0;
    }

public:
    std::string mRawQuery;

private:
    Transport& mTransport;
    Connection& mConnection;
    const int mTimeout;
    http_parser mParser;
    std::string mUrl, mField, mValue, mBody;
    bool mInValue = false;
    bool mHeadersComplete = false;
    bool mComplete = false;
    bool mKeepAlive = false;
    bool mDuplicated = false;
};

class HttpResponse
{
public:
    HttpResponse(Transport& transport, Connection& connection, int timeout)
        : mTransport(transport), mConnection(connection), mTimeout(timeout),
          mRequestId(randomString(16, "0123456789ABCDEF")) {}

    void set(const std::string& name, const std::string& value) { mHeaders[name] = value; }

    // contentLength: nullopt for chunked
    void begin(int status, std::optional<uint64_t> contentLength)
    {
        std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason(status) + "\r\n";
        set("Date", httpDate(now()));
        set("Server", "MEGAcmd");
        set("x-amz-request-id", mRequestId);
        if (contentLength)
        {
            set("Content-Length", std::to_string(*contentLength));
        }
        else if (status != 204 && status != 304)
        {
            set("Transfer-Encoding", "chunked");
            mChunked = true;
        }
        if (mClose)
        {
            set("Connection", "close");
        }
        for (const auto& [name, value] : mHeaders)
        {
            if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || (c && std::strchr("!#$%&'*+-.^_`|~", c)); }))
            {
                throw S3Error(400, "InvalidArgument", "Invalid header name");
            }
            // Values can come from the query or from attributes written by other clients
            if (std::any_of(value.begin(), value.end(), [](unsigned char c) { return (c < 0x20 && c != '\t') || c == 0x7f; }))
            {
                throw S3Error(400, "InvalidArgument", "Invalid value for header " + name);
            }
            out += name + ": " + value + "\r\n";
        }
        mStatus = status;
        mStarted = true;
        mTransport.write(mConnection, out + "\r\n", mTimeout);
    }

    void write(const char* data, size_t len)
    {
        if (!len || mHead)
        {
            return;
        }
        std::string out;
        if (mChunked)
        {
            char size[32];
            std::snprintf(size, sizeof(size), "%zx\r\n", len);
            out = size;
        }
        out.append(data, len);
        if (mChunked)
        {
            out += "\r\n";
        }
        mTransport.write(mConnection, std::move(out), mTimeout);
    }

    void end()
    {
        if (mChunked)
        {
            mTransport.write(mConnection, "0\r\n\r\n", mTimeout);
        }
    }

    void full(int status, const std::string& body = {}, const std::string& type = "application/xml")
    {
        if (!body.empty())
        {
            set("Content-Type", type);
        }
        if (status == 204 || status == 304)
        {
            begin(status, {});
            return;
        }
        begin(status, body.size());
        write(body.data(), body.size());
    }

    void sendContinue() { mTransport.write(mConnection, "HTTP/1.1 100 Continue\r\n\r\n", mTimeout); }

    static std::string errorBody(const S3Error& e, const std::string& resource, const std::string& requestId)
    {
        return "<Error><Code>" + xmlEscape(e.mCode) + "</Code><Message>" + xmlEscape(e.what()) + "</Message><Resource>"
               + xmlEscape(resource) + "</Resource><RequestId>" + requestId + "</RequestId></Error>";
    }

    void error(const S3Error& e, const std::string& resource)
    {
        mHeaders.clear();
        if (e.mStatus == 503)
        {
            set("Retry-After", "5");
        }
        full(e.mStatus, XML_HEADER + errorBody(e, resource, mRequestId));
    }

    bool mHead = false;
    bool mClose = false;
    bool mStarted = false;
    int mStatus = 0;

private:
    Transport& mTransport;
    Connection& mConnection;
    const int mTimeout;

public:
    const std::string mRequestId;

private:
    std::map<std::string, std::string> mHeaders;
    bool mChunked = false;
};

struct Part
{
    std::string mMd5; // raw
    uint64_t mSize = 0;
    std::shared_ptr<SpoolFile> mFile;
};

struct MultipartUpload
{
    std::string mBucket, mRoot, mKey, mAccessKeyId;
    ObjectHeaders mHeaders;
    std::mutex mMutex; // protects what follows. Held while completing
    std::map<int, Part> mParts;
    bool mAborted = false;
    std::string mFinalEtag; // when completed
    std::atomic<bool> mCompleted{false};
    std::vector<std::pair<int, std::string>> mFinalParts;
    std::atomic<int64_t> mLastUsed{now()};
};

} // namespace

// ---------------------------------------------------------------- S3

class Server::Impl
{
public:
    Impl(std::shared_ptr<Backend> backend, ServerOptions options)
        : mBackend(std::move(backend)), mOptions(std::move(options)),
          mTransport(mOptions.mMaxConnections, [this](std::shared_ptr<Connection> c) { serve(*c); }) {}

    ~Impl() { stop(); }

    bool start(std::string& error)
    {
        std::error_code ec;
        fs::remove_all(mOptions.mSpoolDir, ec); // uploads do not survive a restart
        fs::create_directories(mOptions.mSpoolDir, ec);
        if (ec)
        {
            error = "Cannot create " + mOptions.mSpoolDir.string() + ": " + ec.message();
            return false;
        }
        fs::permissions(mOptions.mSpoolDir, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (ec)
        {
            error = "Cannot make " + mOptions.mSpoolDir.string() + " private: " + ec.message();
            return false;
        }
        return mTransport.start(mOptions.mLocalOnly, mOptions.mPort, error);
    }

    void stop()
    {
        mBackend->interrupt();
        mTransport.stop();
        std::lock_guard<std::mutex> g(mMutex);
        mUploads.clear();
    }

    int port() const { return mTransport.port(); }

    void setBuckets(std::map<std::string, Bucket> buckets)
    {
        std::lock_guard<std::mutex> g(mMutex);
        mBuckets = std::move(buckets);
        // Another folder could be served with the same name now, or later
        for (auto it = mUploads.begin(); it != mUploads.end();)
        {
            const auto bucket = mBuckets.find(it->second->mBucket);
            it = bucket == mBuckets.end() || bucket->second.mRoot != it->second->mRoot ? mUploads.erase(it) : std::next(it);
        }
        bool changed = false;
        for (auto it = mPolicies.begin(); it != mPolicies.end();)
        {
            const bool gone = !mBuckets.count(it->first);
            changed = changed || gone;
            it = gone ? mPolicies.erase(it) : std::next(it);
        }
        if (changed)
        {
            policiesChanged();
        }
    }

    void setKeys(std::vector<AccessKey> keys)
    {
        std::lock_guard<std::mutex> g(mMutex);
        mKeys = std::move(keys);
    }

    void setPolicies(const Policies& policies, std::function<void(const Policies&)> onChange)
    {
        std::lock_guard<std::mutex> g(mMutex);
        mOnPolicies = std::move(onChange);
        for (const auto& [bucket, json] : policies)
        {
            // The keys that it mentions may have been removed since
            mPolicies[bucket] = Policy::parse(json, bucket, [](const std::string&) { return true; });
        }
    }

private:
    void policiesChanged() // with mMutex locked
    {
        Policies all;
        for (const auto& [bucket, policy] : mPolicies)
        {
            all[bucket] = policy.document();
        }
        if (mOnPolicies)
        {
            mOnPolicies(all);
        }
    }

    struct Context
    {
        HttpRequest& req;
        HttpResponse& res;
        AuthResult auth{};
        std::string bucket{};
        std::string key{};
        Bucket target{};
    };

    void serve(Connection& connection)
    {
        try
        {
            while (serveOne(connection)) {}
        }
        catch (const ConnectionLost&) {}
        catch (const std::exception& e)
        {
            LOG_err << "S3: unexpected error: " << e.what();
        }
    }

    bool serveOne(Connection& connection)
    {
        HttpRequest req(mTransport, connection, mOptions.mIdleTimeoutSeconds);
        HttpResponse res(mTransport, connection, mOptions.mIdleTimeoutSeconds);
        const auto fail = [&](const S3Error& e) {
            if (res.mStarted)
            {
                throw ConnectionLost(); // the only way left to tell the client that the response is not complete
            }
            res.mClose = res.mClose || !req.bodyConsumed();
            res.error(e, req.mAuth.mRawPath);
        };
        std::string code;
        try
        {
            res.mClose = true; // if the headers are wrong, whatever follows cannot be trusted
            if (!req.readHeaders())
            {
                return false;
            }
            res.mHead = req.mAuth.mMethod == "HEAD";
            res.mClose = !req.keepAlive();
            Context ctx{req, res};
            handle(ctx);
        }
        catch (const S3Error& e)
        {
            code = e.mCode;
            fail(e);
        }
        catch (const ConnectionLost&)
        {
            throw;
        }
        catch (const std::exception& e)
        {
            LOG_err << "S3: internal error: " << e.what();
            code = "InternalError";
            fail(S3Error(500, code, "We encountered an internal error. Please try again."));
        }
        if (!req.bodyConsumed())
        {
            // Closing with unread data resets the connection, and the client would miss the error
            req.discardBody(MAX_DRAINED, std::chrono::seconds(10));
        }
        // Without the query: it can hold a presigned signature
        LOG_debug << "S3: " << req.mAuth.mMethod << " " << req.mAuth.mRawPath << " " << res.mStatus << " " << code;
        return !res.mClose && req.keepAlive() && req.bodyConsumed();
    }

    // ---- request helpers

    // Refuses what is not understood, so that e.g. PUT /bucket/key?acl never replaces the object
    static void allowQuery(const Context& ctx, const std::set<std::string>& names)
    {
        for (const auto& [name, value] : ctx.req.mAuth.mQuery)
        {
            if (!names.count(name) && !startsWith(name, "X-Amz-") && name != "x-id")
            {
                throw S3Error(501, "NotImplemented", "Not implemented: " + name);
            }
        }
    }

    static void refuseHeaders(const Context& ctx, const std::vector<std::string>& prefixes)
    {
        for (const auto& [name, value] : ctx.req.mAuth.mHeaders)
        {
            for (const auto& prefix : prefixes)
            {
                if (startsWith(name, prefix))
                {
                    throw S3Error(501, "NotImplemented", "A header you provided implies functionality that is not implemented: " + name);
                }
            }
        }
        const std::string acl = ctx.req.header("x-amz-acl");
        if (!acl.empty() && acl != "private" && acl != "bucket-owner-full-control")
        {
            throw S3Error(501, "NotImplemented", "Only private objects are supported");
        }
        const std::string storage = ctx.req.header("x-amz-storage-class");
        if (!storage.empty() && storage != "STANDARD")
        {
            throw S3Error(501, "NotImplemented", "Only the STANDARD storage class is supported");
        }
    }

    static void refuseUnsupportedWrite(const Context& ctx)
    {
        refuseHeaders(ctx, {"if-", "x-amz-server-side-encryption", "x-amz-tagging", "x-amz-object-lock", "x-amz-grant",
                            "x-amz-website", "x-amz-write-offset", "x-amz-if-", "x-amz-copy-source-server-side"});
    }

    static int intQuery(const Context& ctx, const std::string& name, int def, int min, int max)
    {
        const auto* v = ctx.req.query(name);
        if (!v)
        {
            return def;
        }
        if (v->empty() || v->size() > 9 || !std::all_of(v->begin(), v->end(), [](unsigned char c) { return std::isdigit(c); })
            || std::stoi(*v) < min)
        {
            throw S3Error(400, "InvalidArgument", "Invalid value for " + name);
        }
        return std::min(std::stoi(*v), max);
    }

    static bool isPolicyAction(const std::string& action)
    {
        return action == "s3:GetBucketPolicy" || action == "s3:PutBucketPolicy" || action == "s3:DeleteBucketPolicy";
    }

    // The action, as named in policies, that a request needs permission for. Empty if there is no such operation
    static std::string requiredAction(const Context& ctx, const std::string& method)
    {
        const auto& req = ctx.req;
        if (!ctx.key.empty())
        {
            if (method == "GET" || method == "HEAD")
            {
                return req.query("tagging") ? "s3:GetObjectTagging" : "s3:GetObject";
            }
            if (method == "DELETE")
            {
                return req.query("uploadId") ? "s3:AbortMultipartUpload" : "s3:DeleteObject";
            }
            return method == "PUT" || method == "POST" ? "s3:PutObject" : "";
        }
        if (req.query("policy"))
        {
            return method == "GET" ? "s3:GetBucketPolicy" : method == "PUT" ? "s3:PutBucketPolicy" : method == "DELETE" ? "s3:DeleteBucketPolicy" : "";
        }
        if (method == "POST" && req.query("delete"))
        {
            return "s3:DeleteObject";
        }
        if (method == "GET" && req.query("location"))
        {
            return "s3:GetBucketLocation";
        }
        if (method == "GET" && req.query("versioning"))
        {
            return "s3:GetBucketVersioning";
        }
        return method == "GET" || method == "HEAD" ? "s3:ListBucket" : "";
    }

    /**
     * Permissions come from the key itself or from the policy of the bucket, and a Deny in the policy prevails.
     * Policies cannot make a read only key, or a read only bucket, writable.
     * object: null when the action is about the bucket, or about several objects to be checked one by one
     */
    bool isAllowed(const AccessKey& key, const std::string& name, const Bucket* bucket, const std::string& action, const std::string* object)
    {
        const bool changesObjects = action == "s3:PutObject" || action == "s3:DeleteObject" || action == "s3:AbortMultipartUpload";
        if (isPolicyAction(action))
        {
            // Whatever the policy says. If it could give this right, a limited key could then get any other.
            // And if it could take it, there would be no way to fix a wrong policy.
            return key.isAdmin();
        }
        if (changesObjects && (key.mReadOnly || (bucket && bucket->mReadOnly)))
        {
            return false;
        }
        const bool own = key.allowsBucket(name);
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mPolicies.find(name);
        if (it == mPolicies.end())
        {
            return own;
        }
        if (action == "s3:DeleteObject" && !object)
        {
            return own || it->second.mayAllow(key, action);
        }
        const auto decision = it->second.evaluate(key, action, object ? name + "/" + *object : name);
        return decision == Policy::Decision::ALLOW || (own && decision == Policy::Decision::NONE);
    }

    Bucket authorize(const AccessKey& key, const std::string& name, const std::string& action, const std::string* object)
    {
        std::optional<Bucket> bucket;
        {
            std::lock_guard<std::mutex> g(mMutex);
            const auto it = mBuckets.find(name);
            if (it != mBuckets.end())
            {
                bucket = it->second;
            }
        }
        if (!isAllowed(key, name, bucket ? &*bucket : nullptr, action, object))
        {
            throw S3Error(403, "AccessDenied", "Access Denied"); // whether it exists or not
        }
        if (!bucket || !mBackend->rootExists(bucket->mRoot))
        {
            throw S3Error(404, "NoSuchBucket", "The specified bucket does not exist");
        }
        return *bucket;
    }

    // Reads and verifies the body: signature, checksums and length. Returns its md5 (raw)
    std::string receive(Context& ctx, uint64_t maxSize, const std::function<void(const char*, size_t)>& sink, uint64_t* total = nullptr)
    {
        using Mode = PayloadAuth::Mode;
        auto& req = ctx.req;
        const Mode mode = ctx.auth.mPayload.mMode;
        const bool awsChunked = mode == Mode::CHUNKED_SIGNED || mode == Mode::CHUNKED_UNSIGNED;
        if (!req.mContentLength && !req.mChunkedTransfer)
        {
            throw S3Error(411, "MissingContentLength", "You must provide the Content-Length HTTP header");
        }
        const std::string decodedLength = req.header("x-amz-decoded-content-length");
        if (awsChunked && (decodedLength.empty() || decodedLength.size() > 15
                           || !std::all_of(decodedLength.begin(), decodedLength.end(), [](unsigned char c) { return std::isdigit(c); })))
        {
            throw S3Error(411, "MissingContentLength", "You must provide the x-amz-decoded-content-length header");
        }
        const uint64_t announced = awsChunked ? std::stoull(decodedLength) : req.mContentLength.value_or(0);
        if (announced > maxSize)
        {
            throw S3Error(400, "EntityTooLarge", "Your proposed upload exceeds the maximum allowed size");
        }

        const std::string trailer = req.header("x-amz-trailer");
        std::map<std::string, std::unique_ptr<Digest>> digests;
        digests["content-md5"] = Digest::create("md5");
        const std::string checksumPrefix = "x-amz-checksum-";
        const auto addChecksum = [&](const std::string& header) {
            if (startsWith(header, checksumPrefix) && header != "x-amz-checksum-type")
            {
                auto digest = Digest::create(header.substr(checksumPrefix.size()));
                if (!digest)
                {
                    throw S3Error(501, "NotImplemented", "Unknown checksum: " + header);
                }
                digests[header] = std::move(digest);
            }
        };
        for (const auto& [name, value] : req.mAuth.mHeaders)
        {
            if (name != "x-amz-checksum-algorithm")
            {
                addChecksum(name);
            }
        }
        addChecksum(trailer);
        if (mode == Mode::SIGNED)
        {
            digests["sha256"] = Digest::create("sha256");
        }

        uint64_t size = 0;
        const auto consume = [&](const char* data, size_t len) {
            size += len;
            if (size > maxSize)
            {
                throw S3Error(400, "EntityTooLarge", "Your proposed upload exceeds the maximum allowed size");
            }
            for (auto& [name, digest] : digests)
            {
                digest->update(data, len);
            }
            sink(data, len);
        };
        std::optional<AwsChunkedDecoder> decoder;
        if (awsChunked)
        {
            decoder.emplace(ctx.auth.mPayload, !trailer.empty(), consume);
        }

        if (req.header("expect") == "100-continue" && !req.bodyConsumed())
        {
            ctx.res.sendContinue();
        }
        for (std::string data = req.readBody(); !data.empty(); data = req.readBody())
        {
            if (decoder)
            {
                decoder->feed(data.data(), data.size());
            }
            else
            {
                consume(data.data(), data.size());
            }
        }

        if (decoder)
        {
            decoder->finish();
            if (size != announced)
            {
                throw S3Error(400, "IncompleteBody", "The body does not have the announced length");
            }
        }
        std::string md5;
        for (auto& [name, digest] : digests)
        {
            const std::string value = digest->final();
            if (name == "content-md5")
            {
                md5 = value;
            }
            if (name == "sha256")
            {
                if (!constantTimeEquals(hexEncode(value), ctx.auth.mPayload.mSha256Hex))
                {
                    throw S3Error(400, "XAmzContentSHA256Mismatch", "The provided x-amz-content-sha256 does not match what was computed");
                }
                continue;
            }
            std::string expected = req.header(name);
            if (expected.empty() && decoder)
            {
                const auto it = decoder->trailers().find(name);
                if (it != decoder->trailers().end())
                {
                    expected = it->second;
                }
                else if (name == trailer)
                {
                    throw S3Error(400, "MalformedTrailerError", "The announced trailer is missing");
                }
            }
            if (!expected.empty() && expected != base64Encode(value))
            {
                throw S3Error(400, "BadDigest", "The " + name + " you specified did not match what we received");
            }
        }
        if (total)
        {
            *total = size;
        }
        return md5;
    }

    std::string receiveXml(Context& ctx)
    {
        std::string body;
        receive(ctx, MAX_XML_BODY, [&body](const char* d, size_t n) { body.append(d, n); });
        return body;
    }

    std::shared_ptr<SpoolFile> receiveFile(Context& ctx, std::string& md5, uint64_t& size)
    {
        auto file = std::make_shared<SpoolFile>(mOptions.mSpoolDir);
        std::ofstream out(file->path(), std::ios::binary | std::ios::trunc);
        checkSpool(out);
        md5 = receive(ctx, MAX_PUT_SIZE, [&out](const char* d, size_t n) {
            out.write(d, static_cast<std::streamsize>(n));
            checkSpool(out);
        }, &size);
        out.close();
        checkSpool(out);
        return file;
    }

    static ObjectHeaders objectHeaders(const Context& ctx)
    {
        ObjectHeaders out;
        size_t metadata = 0;
        for (const auto& [name, value] : ctx.req.mAuth.mHeaders)
        {
            if (startsWith(name, "x-amz-meta-"))
            {
                metadata += name.size() - std::strlen("x-amz-meta-") + value.size();
                out[name] = value;
            }
            else if (name == "content-type" || name == "cache-control" || name == "content-disposition" || name == "content-language" || name == "expires")
            {
                metadata += value.size();
                out[name] = value;
            }
            else if (name == "content-encoding")
            {
                // aws-chunked belongs to the transfer, not to the object
                std::stringstream ss(value);
                std::string item, kept;
                while (std::getline(ss, item, ','))
                {
                    item.erase(0, item.find_first_not_of(' '));
                    if (!item.empty() && item != "aws-chunked")
                    {
                        kept += (kept.empty() ? "" : ",") + item;
                    }
                }
                if (!kept.empty())
                {
                    out[name] = kept;
                }
            }
        }
        if (metadata > MAX_USER_METADATA)
        {
            throw S3Error(400, "MetadataTooLarge", "Your metadata headers exceed the maximum allowed metadata size");
        }
        return out;
    }

    // ---- dispatching

    void handle(Context& ctx)
    {
        auto& req = ctx.req;
        const std::string& method = req.mAuth.mMethod;
        req.mAuth.mQuery = parseQuery(req.mRawQuery);
        ctx.auth = authenticate(req.mAuth, [this](const std::string& id) -> std::optional<AccessKey> {
            std::lock_guard<std::mutex> g(mMutex);
            for (const auto& k : mKeys)
            {
                if (k.mId == id)
                {
                    return k;
                }
            }
            return {};
        }, now());

        const std::string path = uriDecode(req.mAuth.mRawPath);
        if (path.empty() || path[0] != '/')
        {
            throw S3Error(400, "InvalidURI", "Couldn't parse the specified URI");
        }
        const size_t slash = path.find('/', 1);
        ctx.bucket = path.substr(1, slash == std::string::npos ? std::string::npos : slash - 1);
        ctx.key = slash == std::string::npos ? "" : normalizeKey(path.substr(slash + 1));

        if (ctx.bucket.empty())
        {
            if (method != "GET" || !ctx.key.empty())
            {
                throw S3Error(405, "MethodNotAllowed", "The specified method is not allowed against this resource");
            }
            allowQuery(ctx, {"max-buckets", "prefix", "continuation-token"});
            return listBuckets(ctx);
        }

        if (method == "PUT" && ctx.key.empty() && req.mAuth.mQuery.empty())
        {
            return createBucket(ctx);
        }
        const std::string action = requiredAction(ctx, method);
        if (action.empty())
        {
            throw S3Error(501, "NotImplemented", "Not implemented");
        }
        ctx.target = authorize(ctx.auth.mKey, ctx.bucket, action, ctx.key.empty() ? nullptr : &ctx.key);
        return ctx.key.empty() ? handleBucket(ctx, method) : handleObject(ctx, method);
    }

    void handleBucket(Context& ctx, const std::string& method)
    {
        const auto& req = ctx.req;
        if (req.query("policy"))
        {
            allowQuery(ctx, {"policy"});
            return handlePolicy(ctx, method);
        }
        if (method == "HEAD")
        {
            allowQuery(ctx, {});
            return ctx.res.full(200);
        }
        if (method == "GET" && req.query("location"))
        {
            allowQuery(ctx, {"location"});
            return ctx.res.full(200, std::string(XML_HEADER) + "<LocationConstraint" + XMLNS + "></LocationConstraint>");
        }
        if (method == "GET" && req.query("versioning"))
        {
            allowQuery(ctx, {"versioning"});
            return ctx.res.full(200, std::string(XML_HEADER) + "<VersioningConfiguration" + XMLNS + "></VersioningConfiguration>");
        }
        if (method == "GET")
        {
            allowQuery(ctx, {"list-type", "prefix", "delimiter", "max-keys", "marker", "start-after", "continuation-token", "encoding-type", "fetch-owner"});
            return listObjects(ctx);
        }
        if (method == "POST" && req.query("delete"))
        {
            allowQuery(ctx, {"delete"});
            return deleteObjects(ctx);
        }
        throw S3Error(501, "NotImplemented", "Not implemented");
    }

    void handleObject(Context& ctx, const std::string& method)
    {
        const auto& req = ctx.req;
        if (method == "GET" && req.query("tagging"))
        {
            allowQuery(ctx, {"tagging"});
            find(ctx.target.mRoot, ctx.key);
            // There are never any. Some clients ask before copying
            return ctx.res.full(200, std::string(XML_HEADER) + "<Tagging" + XMLNS + "><TagSet></TagSet></Tagging>");
        }
        if (method == "GET" || method == "HEAD")
        {
            allowQuery(ctx, {"response-content-type", "response-content-language", "response-expires", "response-cache-control",
                             "response-content-disposition", "response-content-encoding"});
            return getObject(ctx);
        }
        if (method == "PUT" && req.query("uploadId"))
        {
            allowQuery(ctx, {"uploadId", "partNumber"});
            return uploadPart(ctx);
        }
        if (method == "PUT")
        {
            allowQuery(ctx, {});
            return req.has("x-amz-copy-source") ? copyObject(ctx) : putObject(ctx);
        }
        if (method == "POST" && req.query("uploads"))
        {
            allowQuery(ctx, {"uploads"});
            return createMultipart(ctx);
        }
        if (method == "POST" && req.query("uploadId"))
        {
            allowQuery(ctx, {"uploadId"});
            return completeMultipart(ctx);
        }
        if (method == "DELETE" && req.query("uploadId"))
        {
            allowQuery(ctx, {"uploadId"});
            return abortMultipart(ctx);
        }
        if (method == "DELETE")
        {
            allowQuery(ctx, {});
            refuseUnsupportedWrite(ctx);
            remove(ctx.target.mRoot, ctx.key);
            return ctx.res.full(204);
        }
        throw S3Error(501, "NotImplemented", "Not implemented");
    }

    // ---- buckets

    void handlePolicy(Context& ctx, const std::string& method)
    {
        if (method == "GET")
        {
            std::string document;
            {
                std::lock_guard<std::mutex> g(mMutex);
                const auto it = mPolicies.find(ctx.bucket);
                if (it == mPolicies.end())
                {
                    throw S3Error(404, "NoSuchBucketPolicy", "The bucket policy does not exist");
                }
                document = it->second.document();
            }
            return ctx.res.full(200, document, "application/json");
        }
        std::optional<Policy> policy;
        if (method == "PUT")
        {
            const std::string document = receiveXml(ctx); // it is JSON, but received in the same way
            policy = Policy::parse(document, ctx.bucket, [this](const std::string& principal) {
                std::lock_guard<std::mutex> g(mMutex);
                return std::any_of(mKeys.begin(), mKeys.end(), [&](const AccessKey& k) { return k.mId == principal || k.mLabel == principal; });
            });
        }
        {
            std::lock_guard<std::mutex> g(mMutex);
            if (!mBuckets.count(ctx.bucket))
            {
                throw S3Error(404, "NoSuchBucket", "The specified bucket does not exist"); // removed meanwhile
            }
            if (policy)
            {
                mPolicies[ctx.bucket] = std::move(*policy);
            }
            else
            {
                mPolicies.erase(ctx.bucket);
            }
            policiesChanged();
        }
        ctx.res.full(204);
    }

    void listBuckets(Context& ctx)
    {
        std::map<std::string, Bucket> buckets;
        {
            std::lock_guard<std::mutex> g(mMutex);
            buckets = mBuckets;
        }
        const size_t max = static_cast<size_t>(intQuery(ctx, "max-buckets", 10000, 1, 10000));
        const std::string prefix = ctx.req.queryOr("prefix", ""), after = ctx.req.queryOr("continuation-token", "");
        std::string last, next; // the token is the last name listed
        size_t count = 0;
        std::string out = std::string(XML_HEADER) + "<ListAllMyBucketsResult" + XMLNS + ">" + OWNER + "<Buckets>";
        for (const auto& [name, bucket] : buckets)
        {
            if (name > after && startsWith(name, prefix) && isAllowed(ctx.auth.mKey, name, &bucket, "s3:ListBucket", nullptr) && mBackend->rootExists(bucket.mRoot))
            {
                if (count++ == max)
                {
                    next = "<ContinuationToken>" + last + "</ContinuationToken>";
                    break;
                }
                last = name;
                out += "<Bucket><Name>" + name + "</Name><CreationDate>" + isoDate(0) + "</CreationDate></Bucket>";
            }
        }
        ctx.res.full(200, out + "</Buckets>" + next + "</ListAllMyBucketsResult>");
    }

    void createBucket(Context& ctx)
    {
        // Buckets are created with the s3 command. Clients that create them just in case are happy with this answer.
        try
        {
            authorize(ctx.auth.mKey, ctx.bucket, "s3:ListBucket", nullptr);
        }
        catch (const S3Error& e)
        {
            if (e.mStatus == 404)
            {
                throw S3Error(403, "AccessDenied", "Buckets can only be added with the s3 command of MEGAcmd");
            }
            throw;
        }
        throw S3Error(409, "BucketAlreadyOwnedByYou", "The bucket already exists, and you own it");
    }

    struct Listing
    {
        std::string mPrefix, mDelimiter, mMarker;
        size_t mMax = 1000;
        std::vector<std::pair<std::string, Object>> mItems; // common prefixes have mIsFolder set
        bool mTruncated = false;
    };

    // Folders without contents are listed as empty objects whose key ends in "/", as S3 consoles do
    static Object folderMarker(const Object& folder)
    {
        Object o;
        o.mModified = folder.mModified;
        o.mEtag = "d41d8cd98f00b204e9800998ecf8427e"; // md5 of nothing
        return o;
    }

    static bool addToListing(Listing& l, const std::string& key, const Object& object)
    {
        if (!startsWith(key, l.mPrefix) || (key <= l.mMarker))
        {
            return true;
        }
        std::string name = key;
        Object o = object;
        o.mIsFolder = false;
        if (!l.mDelimiter.empty())
        {
            const size_t pos = key.find(l.mDelimiter, l.mPrefix.size());
            if (pos != std::string::npos)
            {
                name = key.substr(0, pos + l.mDelimiter.size());
                o.mIsFolder = true;
                if (name == l.mMarker || (!l.mItems.empty() && l.mItems.back().first == name))
                {
                    return true;
                }
            }
        }
        if (l.mItems.size() == l.mMax)
        {
            l.mTruncated = true;
            return false;
        }
        l.mItems.emplace_back(name, o);
        return true;
    }

    // Visits keys in the order S3 lists them. Returns false when the page is full
    bool walk(Listing& l, const std::string& root, Path& folder, const std::string& base)
    {
        auto children = mBackend->list(root, folder);
        if (!children)
        {
            return true; // deleted meanwhile
        }
        std::vector<std::pair<std::string, const Object*>> sorted;
        for (const auto& child : *children)
        {
            // Other MEGA clients can create names that no key can refer to
            if (child.mName.empty() || child.mName == "." || child.mName == ".." || child.mName.find('/') != std::string::npos)
            {
                continue;
            }
            // Folders are sorted with their slash: "a.txt" goes before "a/b"
            const std::string key = base + child.mName + (child.mIsFolder ? "/" : "");
            if (key.size() > 1024)
            {
                continue;
            }
            const bool relevant = startsWith(key, l.mPrefix) || (child.mIsFolder && startsWith(l.mPrefix, key));
            const bool alreadyListed = key <= l.mMarker && !(child.mIsFolder && startsWith(l.mMarker, key) && !(l.mMarker == key && l.mDelimiter == "/" && key.size() > l.mPrefix.size()));
            if (relevant && !alreadyListed)
            {
                sorted.emplace_back(key, &child);
            }
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [key, child] : sorted)
        {
            bool more;
            if (!child->mIsFolder)
            {
                more = addToListing(l, key, *child);
            }
            else if (l.mDelimiter == "/" && key.size() > l.mPrefix.size() && !startsWith(l.mMarker, key))
            {
                more = addToListing(l, key, *child); // no need to look inside
            }
            else
            {
                folder.push_back(child->mName);
                const auto grandchildren = mBackend->list(root, folder);
                more = grandchildren && grandchildren->empty() ? addToListing(l, key, folderMarker(*child)) : walk(l, root, folder, key);
                folder.pop_back();
            }
            if (!more)
            {
                return false;
            }
        }
        return true;
    }

    void listObjects(Context& ctx)
    {
        const auto& req = ctx.req;
        const bool v2 = req.queryOr("list-type", "") == "2";
        const std::string encoding = req.queryOr("encoding-type", "");
        if (!encoding.empty() && encoding != "url")
        {
            throw S3Error(400, "InvalidArgument", "Invalid encoding-type");
        }
        const auto encode = [&encoding](const std::string& s) { return encoding.empty() ? xmlEscape(s) : uriEncode(s, false); };

        Listing l;
        l.mPrefix = req.queryOr("prefix", "");
        l.mDelimiter = req.queryOr("delimiter", "");
        l.mMax = static_cast<size_t>(intQuery(ctx, "max-keys", 1000, 0, 1000));
        const std::string token = req.queryOr("continuation-token", "");
        if (v2)
        {
            l.mMarker = req.queryOr("start-after", "");
            if (!token.empty())
            {
                // The token is the last key listed, encoded so that clients treat it as opaque
                try
                {
                    l.mMarker = uriDecode(token);
                }
                catch (const S3Error&)
                {
                    throw S3Error(400, "InvalidArgument", "The continuation token provided is incorrect");
                }
            }
        }
        else
        {
            l.mMarker = req.queryOr("marker", "");
        }
        if (l.mMax)
        {
            Path folder;
            walk(l, ctx.target.mRoot, folder, "");
        }

        std::string out = std::string(XML_HEADER) + "<ListBucketResult" + XMLNS + "><Name>" + ctx.bucket + "</Name><Prefix>" + encode(l.mPrefix) + "</Prefix>";
        out += "<MaxKeys>" + std::to_string(l.mMax) + "</MaxKeys><IsTruncated>" + (l.mTruncated ? "true" : "false") + "</IsTruncated>";
        if (!l.mDelimiter.empty())
        {
            out += "<Delimiter>" + encode(l.mDelimiter) + "</Delimiter>";
        }
        if (!encoding.empty())
        {
            out += "<EncodingType>url</EncodingType>";
        }
        const std::string owner = !v2 || req.queryOr("fetch-owner", "") == "true" ? OWNER : "";
        const std::string last = l.mItems.empty() ? "" : l.mItems.back().first;
        if (v2)
        {
            out += "<KeyCount>" + std::to_string(l.mItems.size()) + "</KeyCount>";
            if (!token.empty())
            {
                out += "<ContinuationToken>" + xmlEscape(token) + "</ContinuationToken>";
            }
            if (req.query("start-after"))
            {
                out += "<StartAfter>" + encode(req.queryOr("start-after", "")) + "</StartAfter>";
            }
            if (l.mTruncated)
            {
                out += "<NextContinuationToken>" + uriEncode(last) + "</NextContinuationToken>";
            }
        }
        else
        {
            out += "<Marker>" + encode(l.mMarker) + "</Marker>";
            if (l.mTruncated)
            {
                out += "<NextMarker>" + encode(last) + "</NextMarker>";
            }
        }
        for (const auto& [name, o] : l.mItems)
        {
            if (!o.mIsFolder)
            {
                out += "<Contents><Key>" + encode(name) + "</Key><LastModified>" + isoDate(o.mModified) + "</LastModified><ETag>&quot;"
                       + xmlEscape(o.mEtag) + "&quot;</ETag><Size>" + std::to_string(o.mSize) + "</Size>" + owner + "<StorageClass>STANDARD</StorageClass></Contents>";
            }
        }
        for (const auto& [name, o] : l.mItems)
        {
            if (o.mIsFolder)
            {
                out += "<CommonPrefixes><Prefix>" + encode(name) + "</Prefix></CommonPrefixes>";
            }
        }
        ctx.res.full(200, out + "</ListBucketResult>");
    }

    // ---- objects

    static bool isFolderMarker(const std::string& key) { return !key.empty() && key.back() == '/'; }

    static Path folderPath(const std::string& key)
    {
        Path path = splitKey(key);
        path.pop_back();
        return path;
    }

    Object find(const std::string& root, const std::string& key)
    {
        if (isFolderMarker(key))
        {
            const auto folder = mBackend->getFolder(root, folderPath(key));
            const auto children = mBackend->list(root, folderPath(key));
            if (folder && children && children->empty())
            {
                return folderMarker(*folder);
            }
        }
        else if (auto o = mBackend->getFile(root, splitKey(key)))
        {
            return *o;
        }
        throw S3Error(404, "NoSuchKey", "The specified key does not exist");
    }

    void remove(const std::string& root, const std::string& key)
    {
        if (isFolderMarker(key))
        {
            mBackend->removeFolderIfEmpty(root, folderPath(key));
        }
        else
        {
            mBackend->removeFile(root, splitKey(key));
        }
    }

    static bool etagMatches(const std::string& header, const std::string& etag)
    {
        std::stringstream ss(header);
        std::string item;
        while (std::getline(ss, item, ','))
        {
            item.erase(0, item.find_first_not_of(" \t"));
            item.erase(item.find_last_not_of(" \t") + 1);
            if (startsWith(item, "W/"))
            {
                item.erase(0, 2);
            }
            if (item == "*" || item == etag || item == "\"" + etag + "\"")
            {
                return true;
            }
        }
        return false;
    }

    void getObject(Context& ctx)
    {
        auto& req = ctx.req;
        auto& res = ctx.res;
        refuseHeaders(ctx, {"x-amz-server-side-encryption-customer"});
        const Object o = find(ctx.target.mRoot, ctx.key);

        const auto ifModified = parseHttpDate(req.header("if-modified-since"));
        const auto ifUnmodified = parseHttpDate(req.header("if-unmodified-since"));
        if (req.has("if-match") ? !etagMatches(req.header("if-match"), o.mEtag) : (ifUnmodified && o.mModified > *ifUnmodified))
        {
            throw S3Error(412, "PreconditionFailed", "At least one of the preconditions you specified did not hold");
        }

        res.set("ETag", "\"" + o.mEtag + "\"");
        res.set("Last-Modified", httpDate(o.mModified));
        if (req.has("if-none-match") ? etagMatches(req.header("if-none-match"), o.mEtag) : (ifModified && o.mModified <= *ifModified))
        {
            return res.full(304);
        }

        res.set("Accept-Ranges", "bytes");
        res.set("X-Content-Type-Options", "nosniff");
        res.set("Content-Type", "binary/octet-stream");
        static const std::map<std::string, std::string> canonical = {
            {"content-type", "Content-Type"}, {"cache-control", "Cache-Control"}, {"content-disposition", "Content-Disposition"},
            {"content-language", "Content-Language"}, {"content-encoding", "Content-Encoding"}, {"expires", "Expires"}};
        for (const auto& [name, value] : o.mHeaders)
        {
            const auto it = canonical.find(name);
            res.set(it == canonical.end() ? name : it->second, value);
        }
        for (const auto& [name, nice] : canonical)
        {
            if (const auto* v = req.query("response-" + name))
            {
                res.set(nice, *v);
            }
        }

        std::optional<ByteRange> range;
        if (req.has("range") && (!req.has("if-range") || etagMatches(req.header("if-range"), o.mEtag)))
        {
            range = parseRange(req.header("range"), o.mSize);
        }
        const int64_t offset = range ? range->mStart : 0;
        const int64_t length = range ? range->mLength : o.mSize;
        if (range)
        {
            res.set("Content-Range", "bytes " + std::to_string(offset) + "-" + std::to_string(offset + length - 1) + "/" + std::to_string(o.mSize));
        }

        const int status = range ? 206 : 200;
        const auto begin = [&] { res.begin(status, static_cast<uint64_t>(length)); };
        if (res.mHead || length == 0)
        {
            return begin();
        }
        int64_t sent = 0;
        mBackend->read(o, offset, length, [&](const char* data, size_t n) {
            if (!res.mStarted)
            {
                begin(); // only now, so that failing to read is still a proper error
            }
            res.write(data, n);
            sent += static_cast<int64_t>(n);
            return true;
        });
        if (sent != length)
        {
            throw S3Error(503, "ServiceUnavailable", "The object could not be read");
        }
    }

    void putObject(Context& ctx)
    {
        refuseUnsupportedWrite(ctx);
        const Path path = splitKey(ctx.key); // before accepting the body
        const ObjectHeaders headers = objectHeaders(ctx);
        std::string md5;
        uint64_t size = 0;
        const auto file = receiveFile(ctx, md5, size);
        std::string etag = hexEncode(md5);
        if (isFolderMarker(ctx.key))
        {
            if (size)
            {
                throw S3Error(400, "InvalidArgument", "Keys ending in \"/\" are folders, and cannot have contents");
            }
            mBackend->makeFolder(ctx.target.mRoot, folderPath(ctx.key));
        }
        else
        {
            etag = mBackend->put(ctx.target.mRoot, path, file->path(), etag, headers).mEtag;
        }
        ctx.res.set("ETag", "\"" + etag + "\"");
        ctx.res.full(200);
    }

    // Bucket and key. The caller has to authorize reading it
    static std::pair<std::string, std::string> copySource(const Context& ctx)
    {
        std::string source = uriDecode(ctx.req.header("x-amz-copy-source"));
        if (!source.empty() && source[0] == '/')
        {
            source.erase(0, 1);
        }
        const size_t slash = source.find('/');
        if (slash == std::string::npos || source.find("?versionId=") != std::string::npos)
        {
            throw S3Error(400, "InvalidArgument", "Invalid copy source");
        }
        return {source.substr(0, slash), normalizeKey(source.substr(slash + 1))};
    }

    void copyObject(Context& ctx)
    {
        refuseUnsupportedWrite(ctx);
        refuseHeaders(ctx, {"x-amz-copy-source-if-", "x-amz-copy-source-range"});
        const Path path = splitKey(ctx.key);
        const auto [sourceBucket, sourceKey] = copySource(ctx);
        const std::string directive = ctx.req.header("x-amz-metadata-directive");
        const bool replace = directive == "REPLACE";
        if (!directive.empty() && !replace && directive != "COPY")
        {
            throw S3Error(400, "InvalidArgument", "Unknown metadata directive");
        }
        if (sourceBucket == ctx.bucket && sourceKey == ctx.key && !replace)
        {
            throw S3Error(400, "InvalidRequest", "This copy request is illegal because it is trying to copy an object to itself without changing its metadata");
        }
        receiveXml(ctx); // there should not be any
        const Object from = find(authorize(ctx.auth.mKey, sourceBucket, "s3:GetObject", &sourceKey).mRoot, sourceKey);
        Object to = from;
        if (isFolderMarker(ctx.key) != isFolderMarker(sourceKey))
        {
            throw S3Error(400, "InvalidArgument", "Folders and files cannot be copied to each other");
        }
        if (isFolderMarker(ctx.key))
        {
            mBackend->makeFolder(ctx.target.mRoot, folderPath(ctx.key));
        }
        else
        {
            to = mBackend->copy(from, ctx.target.mRoot, path, replace ? objectHeaders(ctx) : from.mHeaders);
        }
        ctx.res.full(200, std::string(XML_HEADER) + "<CopyObjectResult" + XMLNS + "><LastModified>" + isoDate(to.mModified)
                              + "</LastModified><ETag>&quot;" + xmlEscape(to.mEtag) + "&quot;</ETag></CopyObjectResult>");
    }

    static XmlElement rootElement(const std::string& body, const std::string& name)
    {
        XmlElement e = parseXml(body);
        if (e.mName != name)
        {
            throw S3Error(400, "MalformedXML", "Expected " + name);
        }
        return e;
    }

    void deleteObjects(Context& ctx)
    {
        refuseUnsupportedWrite(ctx);
        const std::string body = receiveXml(ctx);
        std::vector<std::string> keys;
        bool isQuiet = false;
        for (const auto& e : rootElement(body, "Delete").mChildren)
        {
            if (e.mName == "Quiet")
            {
                isQuiet = e.mText == "true";
                continue;
            }
            if (e.mName != "Object")
            {
                throw S3Error(400, "MalformedXML", "Unexpected element: " + e.mName);
            }
            // Deleting the current object when asked for something more specific would be wrong
            for (const auto& field : e.mChildren)
            {
                if (field.mName != "Key")
                {
                    throw S3Error(501, "NotImplemented", field.mName + " is not supported when deleting");
                }
            }
            if (e.mChildren.size() != 1 || !e.mChildren[0].mChildren.empty())
            {
                throw S3Error(400, "MalformedXML", "Objects must have one key");
            }
            keys.push_back(e.mChildren[0].mText);
        }
        if (keys.empty() || keys.size() > 1000)
        {
            throw S3Error(400, "MalformedXML", "Between 1 and 1000 keys are required");
        }
        std::string out = std::string(XML_HEADER) + "<DeleteResult" + XMLNS + ">";
        for (const auto& key : keys)
        {
            try
            {
                const std::string normalized = normalizeKey(key);
                if (!isAllowed(ctx.auth.mKey, ctx.bucket, &ctx.target, "s3:DeleteObject", &normalized))
                {
                    throw S3Error(403, "AccessDenied", "Access Denied");
                }
                remove(ctx.target.mRoot, normalized);
                if (!isQuiet)
                {
                    out += "<Deleted><Key>" + xmlEscape(key) + "</Key></Deleted>";
                }
            }
            catch (const S3Error& e)
            {
                out += "<Error><Key>" + xmlEscape(key) + "</Key><Code>" + e.mCode + "</Code><Message>" + xmlEscape(e.what()) + "</Message></Error>";
            }
        }
        ctx.res.full(200, out + "</DeleteResult>");
    }

    // ---- multipart uploads

    std::shared_ptr<MultipartUpload> findUpload(const Context& ctx)
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mUploads.find(*ctx.req.query("uploadId"));
        if (it == mUploads.end() || it->second->mBucket != ctx.bucket || it->second->mRoot != ctx.target.mRoot || it->second->mKey != ctx.key
            || it->second->mAccessKeyId != ctx.auth.mKey.mId)
        {
            throw S3Error(404, "NoSuchUpload", "The specified upload does not exist. It may have been aborted or completed, or MEGAcmd restarted");
        }
        it->second->mLastUsed = now();
        return it->second;
    }

    void createMultipart(Context& ctx)
    {
        refuseUnsupportedWrite(ctx);
        if (splitKey(ctx.key).back().empty())
        {
            throw S3Error(400, "InvalidArgument", "Keys ending in \"/\" are folders, and cannot have contents");
        }
        auto upload = std::make_shared<MultipartUpload>();
        upload->mBucket = ctx.bucket;
        upload->mRoot = ctx.target.mRoot;
        upload->mKey = ctx.key;
        upload->mAccessKeyId = ctx.auth.mKey.mId;
        upload->mHeaders = objectHeaders(ctx);
        receiveOptionalXml(ctx);
        const std::string id = randomString(32, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
        {
            std::lock_guard<std::mutex> g(mMutex);
            // Forget abandoned uploads (and finished ones, kept to answer retries): their parts take disk space
            for (auto it = mUploads.begin(); it != mUploads.end();)
            {
                const int64_t maxAge = it->second->mCompleted ? 3600 : 24 * 3600;
                it = it->second.use_count() == 1 && it->second->mLastUsed < now() - maxAge ? mUploads.erase(it) : std::next(it);
            }
            if (std::count_if(mUploads.begin(), mUploads.end(), [](const auto& u) { return !u.second->mCompleted; }) >= MAX_UPLOADS)
            {
                throw S3Error(503, "SlowDown", "There are too many multipart uploads in progress. Complete or abort some");
            }
            mUploads[id] = upload;
        }
        ctx.res.full(200, std::string(XML_HEADER) + "<InitiateMultipartUploadResult" + XMLNS + "><Bucket>" + ctx.bucket + "</Bucket><Key>"
                              + xmlEscape(ctx.key) + "</Key><UploadId>" + id + "</UploadId></InitiateMultipartUploadResult>");
    }

    void receiveOptionalXml(Context& ctx)
    {
        if (ctx.req.mContentLength || ctx.req.mChunkedTransfer)
        {
            receiveXml(ctx);
        }
    }

    void uploadPart(Context& ctx)
    {
        refuseUnsupportedWrite(ctx);
        refuseHeaders(ctx, {"x-amz-copy-source-if-"});
        const int number = intQuery(ctx, "partNumber", 0, 1, MAX_PART_NUMBER + 1);
        if (number < 1 || number > MAX_PART_NUMBER)
        {
            throw S3Error(400, "InvalidArgument", "Part number must be an integer between 1 and 10000");
        }
        const auto upload = findUpload(ctx);
        const bool isCopy = ctx.req.has("x-amz-copy-source");
        Part part;
        if (isCopy)
        {
            copyPart(ctx, part);
        }
        else
        {
            part.mFile = receiveFile(ctx, part.mMd5, part.mSize);
        }
        const std::string etag = hexEncode(part.mMd5);
        {
            std::lock_guard<std::mutex> g(upload->mMutex);
            if (upload->mAborted || !upload->mFinalEtag.empty())
            {
                throw S3Error(404, "NoSuchUpload", "The upload has been aborted or completed");
            }
            upload->mParts[number] = std::move(part);
        }
        if (isCopy)
        {
            return ctx.res.full(200, std::string(XML_HEADER) + "<CopyPartResult" + XMLNS + "><LastModified>" + isoDate(now())
                                         + "</LastModified><ETag>&quot;" + etag + "&quot;</ETag></CopyPartResult>");
        }
        ctx.res.set("ETag", "\"" + etag + "\"");
        ctx.res.full(200);
    }

    // MEGA cannot copy a piece of a file, so it has to be downloaded
    void copyPart(Context& ctx, Part& part)
    {
        const auto [sourceBucket, sourceKey] = copySource(ctx);
        receiveOptionalXml(ctx); // there should not be any
        const Object from = find(authorize(ctx.auth.mKey, sourceBucket, "s3:GetObject", &sourceKey).mRoot, sourceKey);
        ByteRange range{0, from.mSize};
        if (ctx.req.has("x-amz-copy-source-range"))
        {
            const auto given = parseRange(ctx.req.header("x-amz-copy-source-range"), from.mSize);
            if (!given)
            {
                throw S3Error(400, "InvalidArgument", "Invalid x-amz-copy-source-range");
            }
            range = *given;
        }
        if (static_cast<uint64_t>(range.mLength) > MAX_PUT_SIZE)
        {
            throw S3Error(400, "EntityTooLarge", "Your proposed upload exceeds the maximum allowed size");
        }
        part.mFile = std::make_shared<SpoolFile>(mOptions.mSpoolDir);
        std::ofstream out(part.mFile->path(), std::ios::binary | std::ios::trunc);
        checkSpool(out);
        auto digest = Digest::create("md5");
        if (range.mLength)
        {
            mBackend->read(from, range.mStart, range.mLength, [&](const char* data, size_t n) {
                digest->update(data, n);
                out.write(data, static_cast<std::streamsize>(n));
                checkSpool(out);
                part.mSize += n;
                return true;
            });
        }
        out.close();
        checkSpool(out);
        if (part.mSize != static_cast<uint64_t>(range.mLength))
        {
            throw S3Error(503, "ServiceUnavailable", "The object could not be read");
        }
        part.mMd5 = digest->final();
    }

    void abortMultipart(Context& ctx)
    {
        const auto upload = findUpload(ctx);
        {
            std::lock_guard<std::mutex> g(upload->mMutex);
            upload->mAborted = true;
            upload->mParts.clear();
        }
        std::lock_guard<std::mutex> g(mMutex);
        mUploads.erase(*ctx.req.query("uploadId"));
        ctx.res.full(204);
    }

    // A checksum of the object given when completing the upload: of its contents, or of the checksums of its parts
    struct WholeChecksum
    {
        std::string mName, mExpected;
        bool mOfParts;
        std::unique_ptr<Digest> mDigest;
        std::string mPartValues;

        WholeChecksum(const std::string& name, const std::string& value)
            : mName(name), mExpected(value), mOfParts(value.find('-') != std::string::npos), mDigest(Digest::create(name))
        {
            if (!mDigest)
            {
                throw S3Error(501, "NotImplemented", "Unknown checksum: " + name);
            }
        }

        void endPart()
        {
            if (mOfParts)
            {
                mPartValues += mDigest->final();
                mDigest = Digest::create(mName);
            }
        }

        void check(size_t parts)
        {
            std::string suffix;
            if (mOfParts)
            {
                mDigest->update(mPartValues.data(), mPartValues.size());
                suffix = "-" + std::to_string(parts);
            }
            if (base64Encode(mDigest->final()) + suffix != mExpected)
            {
                throw S3Error(400, "BadDigest", "The " + mName + " you specified did not match what we received");
            }
        }
    };

    // Joins the parts and stores the object. Returns its etag
    std::string finishUpload(MultipartUpload& upload, const std::string& root, const std::vector<std::pair<int, std::string>>& requested, const Headers& checksums)
    {
        std::lock_guard<std::mutex> g(upload.mMutex);
        if (!upload.mFinalEtag.empty())
        {
            if (requested != upload.mFinalParts)
            {
                throw S3Error(400, "InvalidPart", "The upload was already completed, with other parts");
            }
            return upload.mFinalEtag; // a retry, after the client missed our answer
        }
        if (upload.mAborted)
        {
            throw S3Error(404, "NoSuchUpload", "The upload has been aborted");
        }
        // Check everything before the expensive part
        std::vector<const Part*> parts;
        int previous = 0;
        for (const auto& [number, etag] : requested)
        {
            if (number <= previous)
            {
                throw S3Error(400, "InvalidPartOrder", "The list of parts was not in ascending order");
            }
            previous = number;
            const auto it = upload.mParts.find(number);
            if (it == upload.mParts.end() || etag != hexEncode(it->second.mMd5))
            {
                throw S3Error(400, "InvalidPart", "One or more of the specified parts could not be found, or its entity tag did not match");
            }
            parts.push_back(&it->second);
        }
        for (size_t i = 0; i + 1 < parts.size(); ++i)
        {
            if (parts[i]->mSize < 5 * 1024 * 1024)
            {
                throw S3Error(400, "EntityTooSmall", "Your proposed upload is smaller than the minimum allowed size");
            }
        }
        std::vector<WholeChecksum> whole;
        for (const auto& [name, value] : checksums)
        {
            whole.emplace_back(name, value);
        }
        SpoolFile joined(mOptions.mSpoolDir);
        std::string md5s;
        {
            std::ofstream out(joined.path(), std::ios::binary | std::ios::trunc);
            checkSpool(out);
            std::vector<char> buffer(1024 * 1024);
            for (const Part* part : parts)
            {
                md5s += part->mMd5;
                std::ifstream in(part->mFile->path(), std::ios::binary);
                uint64_t copied = 0;
                while (in)
                {
                    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                    out.write(buffer.data(), in.gcount());
                    for (auto& w : whole)
                    {
                        w.mDigest->update(buffer.data(), static_cast<size_t>(in.gcount()));
                    }
                    checkSpool(out);
                    copied += static_cast<uint64_t>(in.gcount());
                }
                if (copied != part->mSize)
                {
                    throw S3Error(500, "InternalError", "A part could not be read back");
                }
                for (auto& w : whole)
                {
                    w.endPart();
                }
            }
            out.close();
            checkSpool(out);
        }
        for (auto& w : whole)
        {
            w.check(parts.size());
        }
        auto digest = Digest::create("md5");
        digest->update(md5s.data(), md5s.size());
        const std::string etag = hexEncode(digest->final()) + "-" + std::to_string(requested.size());
        upload.mFinalEtag = mBackend->put(root, splitKey(upload.mKey), joined.path(), etag, upload.mHeaders).mEtag;
        upload.mFinalParts = requested;
        upload.mCompleted = true;
        upload.mParts.clear();
        return upload.mFinalEtag;
    }

    void completeMultipart(Context& ctx)
    {
        refuseUnsupportedWrite(ctx);
        const auto upload = findUpload(ctx);
        // Checksum headers are about the whole object here, not about this body
        Headers& headers = ctx.req.mAuth.mHeaders;
        Headers checksums;
        const std::string prefix = "x-amz-checksum-";
        for (auto it = headers.begin(); it != headers.end();)
        {
            if (!startsWith(it->first, prefix))
            {
                ++it;
                continue;
            }
            const std::string name = it->first.substr(prefix.size());
            if (name != "type" && name != "algorithm")
            {
                checksums[name] = it->second;
            }
            it = headers.erase(it);
        }
        std::vector<std::pair<int, std::string>> parts;
        for (const auto& e : rootElement(receiveXml(ctx), "CompleteMultipartUpload").mChildren)
        {
            std::string number, etag;
            for (const auto& field : e.mChildren)
            {
                // Those of the parts were verified when they were received
                if (field.mName == "PartNumber" && number.empty())
                {
                    number = field.mText;
                }
                else if (field.mName == "ETag" && etag.empty())
                {
                    etag = field.mText;
                }
                else if (!startsWith(field.mName, "Checksum"))
                {
                    throw S3Error(400, "MalformedXML", "Unexpected element: " + field.mName);
                }
            }
            etag.erase(std::remove(etag.begin(), etag.end(), '"'), etag.end());
            if (e.mName != "Part" || number.empty() || number.size() > 5 || number.find_first_not_of("0123456789") != std::string::npos || etag.empty())
            {
                throw S3Error(400, "MalformedXML", "Every part needs its number and ETag");
            }
            parts.emplace_back(std::atoi(number.c_str()), etag);
        }
        if (parts.empty())
        {
            throw S3Error(400, "MalformedXML", "You must specify at least one part");
        }

        auto result = std::async(std::launch::async, [&] { return finishUpload(*upload, ctx.target.mRoot, parts, checksums); });
        // As S3 does: start answering before knowing the result and send whitespace, so that the client does not time out
        std::string start = XML_HEADER;
        while (result.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
        {
            try
            {
                if (!ctx.res.mStarted)
                {
                    ctx.res.set("Content-Type", "application/xml");
                    ctx.res.begin(200, {});
                    ctx.res.write(start.data(), start.size());
                    start.clear();
                }
                ctx.res.write(" ", 1);
            }
            catch (const ConnectionLost&)
            {
                result.wait(); // finish anyway: the client will probably retry, and get the result
                throw;
            }
        }
        std::string out;
        try
        {
            const std::string etag = result.get();
            out = start + "<CompleteMultipartUploadResult" + XMLNS + "><Location>/" + ctx.bucket + "/" + xmlEscape(uriEncode(ctx.key, false)) + "</Location><Bucket>" + ctx.bucket
                  + "</Bucket><Key>" + xmlEscape(ctx.key) + "</Key><ETag>&quot;" + xmlEscape(etag) + "&quot;</ETag></CompleteMultipartUploadResult>";
        }
        catch (const S3Error& e)
        {
            if (!ctx.res.mStarted)
            {
                throw;
            }
            out = HttpResponse::errorBody(e, ctx.req.mAuth.mRawPath, ctx.res.mRequestId);
        }
        if (!ctx.res.mStarted)
        {
            return ctx.res.full(200, out);
        }
        ctx.res.write(out.data(), out.size());
        ctx.res.end();
    }

    std::shared_ptr<Backend> mBackend;
    const ServerOptions mOptions;
    std::mutex mMutex;
    std::map<std::string, Bucket> mBuckets;
    std::vector<AccessKey> mKeys;
    std::map<std::string, Policy> mPolicies;
    std::function<void(const Policies&)> mOnPolicies;
    std::map<std::string, std::shared_ptr<MultipartUpload>> mUploads;
    Transport mTransport; // last: its threads use the rest
};

Server::Server(std::shared_ptr<Backend> backend, ServerOptions options)
    : mImpl(std::make_unique<Impl>(std::move(backend), std::move(options))) {}
Server::~Server() = default;
bool Server::start(std::string& error) { return mImpl->start(error); }
void Server::stop() { mImpl->stop(); }
int Server::port() const { return mImpl->port(); }
void Server::setBuckets(std::map<std::string, Bucket> buckets) { mImpl->setBuckets(std::move(buckets)); }
void Server::setPolicies(const Policies& policies, std::function<void(const Policies&)> onChange) { mImpl->setPolicies(policies, std::move(onChange)); }
void Server::setKeys(std::vector<AccessKey> keys) { mImpl->setKeys(std::move(keys)); }

} // namespace megacmd::s3
