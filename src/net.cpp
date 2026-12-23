// Prefix Fabric - TCP transport implementation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/net.hpp"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace prefix_fabric {

namespace {

using Clock = std::chrono::steady_clock;

#ifdef _WIN32
std::mutex g_net_mutex;
bool g_net_inited = false;

using Length = int;
int LastCode() { return WSAGetLastError(); }
bool WouldBlock(int e) { return e == WSAEWOULDBLOCK; }
bool Interrupted(int e) { return e == WSAEINTR; }
bool Connecting(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
void CloseSocket(SocketHandle s) { ::closesocket(s); }
bool SetNonBlocking(SocketHandle s) { u_long on = 1; return ::ioctlsocket(s, FIONBIO, &on) == 0; }
std::string CodeText(int e) { return "error " + std::to_string(e); }
constexpr int kSendFlags = 0;
#else
using Length = socklen_t;
int LastCode() { return errno; }
bool WouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
bool Interrupted(int e) { return e == EINTR; }
bool Connecting(int e) { return e == EINPROGRESS || e == EINTR; }
void CloseSocket(SocketHandle s) { ::close(s); }
bool SetNonBlocking(SocketHandle s) {
  const int flags = ::fcntl(s, F_GETFL, 0);
  return flags >= 0 && ::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
std::string CodeText(int e) { return std::strerror(e); }
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;  // a closed peer is an error, not SIGPIPE
#else
constexpr int kSendFlags = 0;
#endif
#endif

Error NetError(const char* what, int code) {
  return Error{ErrorCode::kNetworkError, std::string(what) + ": " + CodeText(code)};
}

enum class Wait { kReady, kTimeout, kCancelled, kFailed };

// Waits for one socket in short steps, so that a cancel flag is seen without
// touching the socket from another thread.
Wait WaitFor(SocketHandle s, bool write, Clock::time_point deadline, bool limited, const std::atomic<bool>* cancel) {
  for (;;) {
    if (cancel && cancel->load()) return Wait::kCancelled;
    int step = 100;
    if (limited) {
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
      if (left <= 0) step = 0;
      else if (left < step) step = static_cast<int>(left);
    } else if (!cancel) {
      step = 1000;
    }
#ifdef _WIN32
    // select reports a refused connection in the exception set.
    fd_set ready, failed;
    FD_ZERO(&ready); FD_SET(s, &ready);
    FD_ZERO(&failed); FD_SET(s, &failed);
    timeval tv{step / 1000, (step % 1000) * 1000};
    const int n = ::select(0, write ? nullptr : &ready, write ? &ready : nullptr, &failed, &tv);
#else
    pollfd p{s, static_cast<short>(write ? POLLOUT : POLLIN), 0};
    const int n = ::poll(&p, 1, step);
#endif
    if (n > 0) return Wait::kReady;
    if (n < 0 && !Interrupted(LastCode())) return Wait::kFailed;
    if (limited && Clock::now() >= deadline) return Wait::kTimeout;
  }
}

Result<void> Outcome(Wait w, const char* what) {
  switch (w) {
    case Wait::kReady: return Result<void>::Ok();
    case Wait::kTimeout: return Result<void>::Err(Error{ErrorCode::kNetworkTimeout, std::string(what) + " timed out"});
    case Wait::kCancelled: return Result<void>::Err(Error{ErrorCode::kNetworkError, std::string(what) + " was cancelled"});
    case Wait::kFailed: break;
  }
  return Result<void>::Err(NetError(what, LastCode()));
}

Clock::time_point DeadlineIn(int timeout_ms) { return Clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 0)); }

void Tune(SocketHandle s) {
  int on = 1;  // small requests and replies go out at once, and a dead peer is noticed
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
  ::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&on), sizeof(on));
}

Result<addrinfo*> Resolve(const std::string& host, std::uint16_t port, bool passive) {
  if (host.empty()) return Result<addrinfo*>::Err(Error{ErrorCode::kInvalidArgument, "no host"});
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_INET;
  hints.ai_flags = passive ? AI_PASSIVE : 0;
  addrinfo* res = nullptr;
  const int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
  if (rc != 0 || !res)
    return Result<addrinfo*>::Err(Error{ErrorCode::kNetworkError, "cannot resolve " + host + " (" + std::to_string(rc) + ")"});
  return Result<addrinfo*>::Ok(res);
}

}  // namespace

#ifdef _WIN32
bool NetInit() {
  std::lock_guard<std::mutex> lk(g_net_mutex);
  if (g_net_inited) return true;
  WSADATA wsa;
  g_net_inited = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  return g_net_inited;
}
void NetShutdown() {
  std::lock_guard<std::mutex> lk(g_net_mutex);
  if (g_net_inited) { WSACleanup(); g_net_inited = false; }
}
#else
bool NetInit() { return true; }
void NetShutdown() {}
#endif

TcpConnection::TcpConnection(TcpConnection&& o) noexcept
    : sock_(std::exchange(o.sock_, kInvalidSocket)), cancel_(std::exchange(o.cancel_, nullptr)) {}
TcpConnection& TcpConnection::operator=(TcpConnection&& o) noexcept {
  if (this != &o) {
    Close();
    sock_ = std::exchange(o.sock_, kInvalidSocket);
    cancel_ = std::exchange(o.cancel_, nullptr);
  }
  return *this;
}

Result<void> TcpConnection::Connect(const std::string& host, std::uint16_t port, int timeout_ms) {
  Close();
  if (!NetInit()) return Result<void>::Err(Error{ErrorCode::kNetworkError, "winsock init"});
  auto res = Resolve(host, port, false);
  if (res.is_err()) return Result<void>::Err(res.error());
  const auto deadline = DeadlineIn(timeout_ms);
  Result<void> last;
  for (const addrinfo* a = res.value(); a; a = a->ai_next) {
    const SocketHandle s = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
    if (s == kInvalidSocket) { last = Result<void>::Err(NetError("socket", LastCode())); continue; }
    if (!SetNonBlocking(s)) last = Result<void>::Err(NetError("socket mode", LastCode()));
    else if (::connect(s, a->ai_addr, static_cast<Length>(a->ai_addrlen)) == 0) last = Result<void>::Ok();
    else if (const int e = LastCode(); !Connecting(e)) last = Result<void>::Err(NetError("connect", e));
    else {
      last = Outcome(WaitFor(s, true, deadline, timeout_ms >= 0, cancel_), "connect");
      if (last.is_ok()) {
        int err = 0;
        Length len = sizeof(err);
        if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0) err = LastCode();
        if (err != 0) last = Result<void>::Err(NetError("connect", err));
      }
    }
    if (last.is_ok()) {
      sock_ = s;
      Tune(s);
      break;
    }
    CloseSocket(s);
  }
  ::freeaddrinfo(res.value());
  return last;
}

void TcpConnection::Adopt(SocketHandle s) {
  Close();
  sock_ = s;
  if (s == kInvalidSocket) return;
  SetNonBlocking(s);
  Tune(s);
}

Result<void> TcpConnection::WaitReadable(int timeout_ms) {
  if (!IsOpen()) return Result<void>::Err(Error{ErrorCode::kNetworkError, "not connected"});
  return Outcome(WaitFor(sock_, false, DeadlineIn(timeout_ms), timeout_ms >= 0, cancel_), "receive");
}

Result<void> TcpConnection::SendAll(const void* data, std::size_t len, int timeout_ms) {
  if (!IsOpen()) return Result<void>::Err(Error{ErrorCode::kNetworkError, "not connected"});
  const auto deadline = DeadlineIn(timeout_ms);
  const char* p = static_cast<const char*>(data);
  std::size_t total = 0;
  while (total < len) {
    const auto chunk = static_cast<int>(std::min<std::size_t>(len - total, 1u << 20));
    const auto n = ::send(sock_, p + total, chunk, kSendFlags);
    if (n > 0) { total += static_cast<std::size_t>(n); continue; }
    const int e = LastCode();
    if (Interrupted(e)) continue;
    if (!WouldBlock(e)) return Result<void>::Err(NetError("send", e));
    auto w = Outcome(WaitFor(sock_, true, deadline, timeout_ms >= 0, cancel_), "send");
    if (w.is_err()) return w;
  }
  return Result<void>::Ok();
}

Result<void> TcpConnection::RecvAll(void* buf, std::size_t len, int timeout_ms) {
  if (!IsOpen()) return Result<void>::Err(Error{ErrorCode::kNetworkError, "not connected"});
  const auto deadline = DeadlineIn(timeout_ms);
  char* p = static_cast<char*>(buf);
  std::size_t total = 0;
  while (total < len) {
    const auto chunk = static_cast<int>(std::min<std::size_t>(len - total, 1u << 20));
    const auto n = ::recv(sock_, p + total, chunk, 0);
    if (n > 0) { total += static_cast<std::size_t>(n); continue; }
    if (n == 0) return Result<void>::Err(Error{ErrorCode::kNetworkError, "the peer closed the connection"});
    const int e = LastCode();
    if (Interrupted(e)) continue;
    if (!WouldBlock(e)) return Result<void>::Err(NetError("receive", e));
    auto w = Outcome(WaitFor(sock_, false, deadline, timeout_ms >= 0, cancel_), "receive");
    if (w.is_err()) return w;
  }
  return Result<void>::Ok();
}

Result<void> TcpConnection::SendFrame(std::string_view payload, int timeout_ms) {
  if (payload.size() > 0xFFFFFFFFULL) return Result<void>::Err(Error{ErrorCode::kProtocolError, "frame too big"});
  const std::uint32_t len = static_cast<std::uint32_t>(payload.size());
  std::string frame;
  frame.reserve(payload.size() + 4);
  for (int i = 0; i < 4; ++i) frame.push_back(static_cast<char>((len >> (8 * i)) & 0xffu));
  frame.append(payload);
  return SendAll(frame.data(), frame.size(), timeout_ms);
}

Result<std::string> TcpConnection::RecvFrame(std::uint64_t max_len, int timeout_ms) {
  const auto deadline = DeadlineIn(timeout_ms);
  std::uint8_t hdr[4];
  auto r = RecvAll(hdr, 4, timeout_ms);
  if (r.is_err()) return Result<std::string>::Err(r.error());
  std::uint32_t len = 0;
  for (int i = 0; i < 4; ++i) len |= static_cast<std::uint32_t>(hdr[i]) << (8 * i);
  if (len > max_len) return Result<std::string>::Err(Error{ErrorCode::kProtocolError, "frame exceeds max_len"});
  std::string out(len, '\0');
  int left = timeout_ms;
  if (timeout_ms >= 0)
    left = static_cast<int>(std::max<long long>(0, std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count()));
  if (len > 0) r = RecvAll(out.data(), len, left);
  if (r.is_err()) return Result<std::string>::Err(r.error());
  return out;
}

void TcpConnection::Close() {
  if (sock_ != kInvalidSocket) CloseSocket(std::exchange(sock_, kInvalidSocket));
}

Result<std::uint16_t> TcpListener::Listen(const std::string& host, std::uint16_t port) {
  using R = Result<std::uint16_t>;
  Close();
  if (!NetInit()) return R::Err(Error{ErrorCode::kNetworkError, "winsock init"});
  auto res = Resolve(host, port, true);
  if (res.is_err()) return R::Err(res.error());
  const addrinfo* a = res.value();
  const SocketHandle s = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
  int on = 1;
#ifdef _WIN32
  constexpr int option = SO_EXCLUSIVEADDRUSE;  // SO_REUSEADDR would let another process share the port
#else
  constexpr int option = SO_REUSEADDR;
#endif
  const char* step = nullptr;
  sockaddr_in bound{};
  Length len = sizeof(bound);
  if (s == kInvalidSocket) step = "socket";
  else if (::setsockopt(s, SOL_SOCKET, option, reinterpret_cast<const char*>(&on), sizeof(on)) != 0) step = "socket option";
  else if (::bind(s, a->ai_addr, static_cast<Length>(a->ai_addrlen)) != 0) step = "bind";
  else if (::listen(s, SOMAXCONN) != 0) step = "listen";
  else if (!SetNonBlocking(s)) step = "socket mode";
  else if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) != 0) step = "getsockname";
  const int code = step ? LastCode() : 0;
  ::freeaddrinfo(res.value());
  if (step) {
    if (s != kInvalidSocket) CloseSocket(s);
    return R::Err(NetError(step, code));
  }
  listen_ = s;
  port_ = ntohs(bound.sin_port);
  return R::Ok(port_);
}

Result<TcpConnection> TcpListener::Accept(int timeout_ms) {
  using R = Result<TcpConnection>;
  if (listen_ == kInvalidSocket) return R::Err(Error{ErrorCode::kNetworkError, "not listening"});
  const auto deadline = DeadlineIn(timeout_ms);
  for (;;) {
    const SocketHandle c = ::accept(listen_, nullptr, nullptr);
    if (c != kInvalidSocket) {
      TcpConnection conn;
      conn.Adopt(c);
      return R::Ok(std::move(conn));
    }
    const int e = LastCode();
    if (Interrupted(e)) continue;
    if (!WouldBlock(e)) return R::Err(NetError("accept", e));
    auto w = Outcome(WaitFor(listen_, false, deadline, timeout_ms >= 0, nullptr), "accept");
    if (w.is_err()) return R::Err(w.error());
  }
}

void TcpListener::Close() {
  if (listen_ != kInvalidSocket) CloseSocket(std::exchange(listen_, kInvalidSocket));
}

}  // namespace prefix_fabric
