// Prefix Fabric - TCP transport + length-prefixed framing.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "prefix_fabric/error.hpp"

namespace prefix_fabric {

// The platform's socket type, without its headers.
#ifdef _WIN32
using SocketHandle = std::uintptr_t;
#else
using SocketHandle = int;
#endif
inline constexpr SocketHandle kInvalidSocket = static_cast<SocketHandle>(-1);

// One-time Winsock initialisation (idempotent, from any thread). Connect and
// Listen do it themselves.
bool NetInit();
void NetShutdown();

// A TCP connection with 4-byte length-prefixed framing (max frame bound enforced
// before allocation). One thread sends or receives at a time. Timeouts are in
// milliseconds and cover the whole call; a negative one waits without limit.
// After a failed or timed-out transfer the stream is out of step: close it.
class TcpConnection {
 public:
  TcpConnection() = default;
  ~TcpConnection() { Close(); }
  TcpConnection(TcpConnection&& o) noexcept;
  TcpConnection& operator=(TcpConnection&& o) noexcept;
  TcpConnection(const TcpConnection&) = delete;
  TcpConnection& operator=(const TcpConnection&) = delete;

  // Connect to host:port. Returns an error on failure (does not throw).
  Result<void> Connect(const std::string& host, std::uint16_t port, int timeout_ms = 5000);
  // Take ownership of an accepted socket.
  void Adopt(SocketHandle s);
  bool IsOpen() const { return sock_ != kInvalidSocket; }
  SocketHandle NativeHandle() const { return sock_; }
  // Every wait ends with an error soon after *cancel becomes true. The flag must
  // outlive the connection.
  void SetCancel(const std::atomic<bool>* cancel) { cancel_ = cancel; }

  // Send one frame (4-byte length + payload). Returns error on failure/short.
  Result<void> SendFrame(std::string_view payload, int timeout_ms = -1);
  // Receive one frame; `max_len` bounds the accepted payload size.
  Result<std::string> RecvFrame(std::uint64_t max_len, int timeout_ms = -1);
  // Waits until something arrives or the peer closes.
  Result<void> WaitReadable(int timeout_ms = -1);
  Result<void> SendAll(const void* data, std::size_t len, int timeout_ms = -1);
  Result<void> RecvAll(void* buf, std::size_t len, int timeout_ms = -1);

  void Close();
 private:
  SocketHandle sock_ = kInvalidSocket;
  const std::atomic<bool>* cancel_ = nullptr;
};

// A TCP listener. Close it only when no thread is in Accept.
class TcpListener {
 public:
  TcpListener() = default;
  ~TcpListener() { Close(); }
  TcpListener(const TcpListener&) = delete;
  TcpListener& operator=(const TcpListener&) = delete;

  // Bind to the IPv4 address or name `host` and listen on port (0 => ephemeral).
  // Returns the bound port. "0.0.0.0" listens on every interface.
  Result<std::uint16_t> Listen(const std::string& host, std::uint16_t port);
  // kNetworkTimeout when nobody connected in time.
  Result<TcpConnection> Accept(int timeout_ms = -1);
  void Close();
  std::uint16_t Port() const { return port_; }
 private:
  SocketHandle listen_ = kInvalidSocket;
  std::uint16_t port_ = 0;
};

}  // namespace prefix_fabric
