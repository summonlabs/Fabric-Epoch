// Fabric Epoch 1.0.0 - Summon Software Labs
#include "socket.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <mutex>
#include <string>
#include <thread>

#include "fabric_epoch/error.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#if defined(_MSC_VER)
// ws2tcpip.h defines an inline WSAGetIPUserMtu() whose error path leaves its
// _Out_ parameter unset. The static analyzer reports C6101 against that
// third-party inline body; Fabric Epoch never calls it and the finding is not
// reachable from first-party code. The suppression is scoped to this one system
// header include and covers no first-party translation unit content.
#pragma warning(push)
#pragma warning(disable : 6101)
#endif
#include <ws2tcpip.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace fabric_epoch::net {
namespace {

#if defined(_WIN32)
using native_handle = SOCKET;
using IoSize = int;
constexpr native_handle kInvalid = INVALID_SOCKET;
#else
using native_handle = int;
using IoSize = std::size_t;
constexpr native_handle kInvalid = -1;
#endif

std::once_flag g_init_flag;

void initialize_once() {
#if defined(_WIN32)
  WSADATA data{};
  if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    throw io_failure("WSAStartup failed");
  }
#endif
}

[[nodiscard]] native_handle to_native(std::intptr_t handle) noexcept {
  return static_cast<native_handle>(handle);
}

void close_native(std::intptr_t handle) noexcept {
#if defined(_WIN32)
  ::closesocket(to_native(handle));
#else
  ::close(to_native(handle));
#endif
}

/// Longest time a transfer waits before its caller is asked again whether to go
/// on. Data ends the wait at once, so this bounds only how late a deadline or a
/// stop request is seen.
constexpr std::uint32_t kWaitSliceMilliseconds = 50;

#if defined(MSG_NOSIGNAL)
// A peer that is gone is an error of this call, never a signal that ends the
// process.
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

[[nodiscard]] bool is_would_block_error() noexcept {
#if defined(_WIN32)
  return ::WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

[[nodiscard]] bool is_interrupted_error() noexcept {
#if defined(_WIN32)
  return ::WSAGetLastError() == WSAEINTR;
#else
  return errno == EINTR;
#endif
}

/// Classifies a socket error as "peer went away" so that it is reported as a
/// clean close rather than an infrastructure failure.
[[nodiscard]] bool is_disconnect_error() noexcept {
#if defined(_WIN32)
  const int code = ::WSAGetLastError();
  return code == WSAECONNRESET || code == WSAECONNABORTED || code == WSAESHUTDOWN ||
         code == WSAENOTCONN || code == WSAENETRESET || code == WSAETIMEDOUT;
#else
  return errno == ECONNRESET || errno == ECONNABORTED || errno == EPIPE || errno == ENOTCONN ||
         errno == ETIMEDOUT;
#endif
}

[[nodiscard]] bool set_non_blocking(native_handle handle) noexcept {
#if defined(_WIN32)
  u_long enabled = 1;
  return ::ioctlsocket(handle, static_cast<long>(FIONBIO), &enabled) == 0;
#else
  const int flags = ::fcntl(handle, F_GETFL, 0);
  return flags >= 0 && ::fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

void set_no_delay(native_handle handle) noexcept {
  int enabled = 1;
  ::setsockopt(handle, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
#if defined(SO_NOSIGPIPE)
  ::setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&enabled), sizeof(enabled));
#endif
}

enum class Interest { Read, Write };

/// Returns false when the budget expired or a signal ended the wait early. A
/// socket error counts as ready: the next operation on the socket reports it,
/// and a loop around this wait cannot spin on it.
[[nodiscard]] bool wait_ready(native_handle handle, Interest interest,
                              std::uint32_t timeout_milliseconds) noexcept {
#if defined(_WIN32)
  fd_set ready;
  FD_ZERO(&ready);
  FD_SET(handle, &ready);
  // A connection attempt that failed is reported here and nowhere else.
  fd_set failed;
  FD_ZERO(&failed);
  FD_SET(handle, &failed);
  timeval budget{};
  budget.tv_sec = static_cast<long>(timeout_milliseconds / 1000u);
  budget.tv_usec = static_cast<long>((timeout_milliseconds % 1000u) * 1000u);
  const bool reading = interest == Interest::Read;
  return ::select(0, reading ? &ready : nullptr, reading ? nullptr : &ready, reading ? nullptr : &failed,
                  &budget) != 0;
#else
  // poll() has no bound on the descriptor value; select() corrupts memory for
  // every descriptor from FD_SETSIZE on.
  pollfd entry{};
  entry.fd = handle;
  entry.events = interest == Interest::Read ? POLLIN : POLLOUT;
  constexpr auto kLongest = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
  const int ready = ::poll(&entry, 1, static_cast<int>(std::min(timeout_milliseconds, kLongest)));
  return ready > 0 || (ready < 0 && errno != EINTR);
#endif
}

}  // namespace

void ensure_initialized() { std::call_once(g_init_flag, initialize_once); }

Socket::~Socket() { close(); }

Socket::Socket(Socket&& other) noexcept : handle_(other.handle_) { other.handle_ = -1; }

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = other.handle_;
    other.handle_ = -1;
  }
  return *this;
}

bool Socket::valid() const noexcept { return handle_ != -1; }

std::intptr_t Socket::release() noexcept {
  const std::intptr_t handle = handle_;
  handle_ = -1;
  return handle;
}

void Socket::close() noexcept {
  if (handle_ == -1) {
    return;
  }
  const std::intptr_t handle = handle_;
  handle_ = -1;
  ::shutdown(to_native(handle), 2 /* SD_BOTH */);
  close_native(handle);
}

void Socket::send_all(std::span<const std::byte> data, const WhileWaiting& while_waiting) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    const std::size_t remaining = data.size() - offset;
    const auto chunk = static_cast<IoSize>(remaining > (1u << 20) ? (1u << 20) : remaining);
    const auto sent =
        ::send(to_native(handle_), reinterpret_cast<const char*>(data.data() + offset), chunk, kSendFlags);
    if (sent > 0) {
      offset += static_cast<std::size_t>(sent);
      continue;
    }
    if (is_would_block_error()) {
      while_waiting();
      (void)wait_ready(to_native(handle_), Interest::Write, kWaitSliceMilliseconds);
      continue;
    }
    if (is_interrupted_error()) {
      continue;
    }
    if (is_disconnect_error()) {
      throw io_failure("peer closed the connection while sending");
    }
    throw io_failure("socket send failed");
  }
}

bool Socket::recv_exact(std::span<std::byte> data, const WhileWaiting& while_waiting) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    const std::size_t remaining = data.size() - offset;
    const auto chunk = static_cast<IoSize>(remaining > (1u << 20) ? (1u << 20) : remaining);
    const auto got = ::recv(to_native(handle_), reinterpret_cast<char*>(data.data() + offset), chunk, 0);
    if (got > 0) {
      offset += static_cast<std::size_t>(got);
      continue;
    }
    if (got == 0) {
      if (offset == 0) {
        return false;
      }
      throw io_failure("peer closed the connection in the middle of a frame");
    }
    if (is_would_block_error()) {
      while_waiting();
      (void)wait_ready(to_native(handle_), Interest::Read, kWaitSliceMilliseconds);
      continue;
    }
    if (is_interrupted_error()) {
      continue;
    }
    if (is_disconnect_error()) {
      if (offset == 0) {
        return false;
      }
      throw io_failure("connection was reset in the middle of a frame");
    }
    throw io_failure("socket receive failed");
  }
  return true;
}

bool Socket::wait_readable(std::uint32_t timeout_milliseconds) {
  return wait_ready(to_native(handle_), Interest::Read, timeout_milliseconds);
}

Listener::Listener(Listener&& other) noexcept
    : handle_(other.handle_), bound_port_(other.bound_port_) {
  other.handle_ = -1;
}

Listener& Listener::operator=(Listener&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = other.handle_;
    bound_port_ = other.bound_port_;
    other.handle_ = -1;
  }
  return *this;
}

Listener::~Listener() { close(); }

void Listener::bind_and_listen(const std::string& address, std::uint16_t port, std::size_t backlog) {
  ensure_initialized();
  close();
  const native_handle handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle == kInvalid) {
    throw io_failure("cannot create a listening socket");
  }
  handle_ = static_cast<std::intptr_t>(handle);

  int reuse = 1;
#if defined(_WIN32)
  // SO_REUSEADDR on Windows lets a second socket bind a port that is still
  // listening; exclusive use makes that second bind fail instead.
  ::setsockopt(handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
  ::setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif

  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = ::htons(port);
  if (::inet_pton(AF_INET, address.c_str(), &endpoint.sin_addr) != 1) {
    close();
    throw invalid_argument("bind address is not a valid IPv4 literal");
  }
  if (::bind(handle, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0) {
    close();
    throw io_failure("cannot bind the coordinator listening socket");
  }
  // A connection can be gone again between the wait and the accept; a blocking
  // accept would then hold the owning thread until the next peer connects.
  if (!set_non_blocking(handle)) {
    close();
    throw io_failure("cannot switch the coordinator socket to non-blocking operation");
  }
  if (::listen(handle, static_cast<int>(backlog)) != 0) {
    close();
    throw io_failure("cannot listen on the coordinator socket");
  }
  sockaddr_in actual{};
#if defined(_WIN32)
  int actual_length = sizeof(actual);
#else
  socklen_t actual_length = sizeof(actual);
#endif
  if (::getsockname(handle, reinterpret_cast<sockaddr*>(&actual), &actual_length) != 0) {
    close();
    throw io_failure("cannot resolve the bound coordinator port");
  }
  bound_port_ = ::ntohs(actual.sin_port);
}

Socket Listener::accept_one(std::uint32_t wait_milliseconds) {
  if (handle_ == -1) {
    return Socket{};
  }
  if (!wait_ready(to_native(handle_), Interest::Read, wait_milliseconds)) {
    return Socket{};
  }
  const native_handle accepted = ::accept(to_native(handle_), nullptr, nullptr);
  if (accepted == kInvalid) {
    if (!is_would_block_error() && !is_interrupted_error() && !is_disconnect_error()) {
      // The connection stays pending (for example without a free descriptor), so
      // the next wait returns at once: pause instead of spinning.
      std::this_thread::sleep_for(std::chrono::milliseconds(std::min(wait_milliseconds, kWaitSliceMilliseconds)));
    }
    return Socket{};
  }
  Socket peer(static_cast<std::intptr_t>(accepted));
  if (!set_non_blocking(accepted)) {
    return Socket{};
  }
  set_no_delay(accepted);
  return peer;
}

void Listener::shutdown() noexcept {
  if (handle_ == -1) {
    return;
  }
  ::shutdown(to_native(handle_), 2 /* SD_BOTH */);
}

void Listener::close() noexcept {
  if (handle_ == -1) {
    return;
  }
  const std::intptr_t handle = handle_;
  handle_ = -1;
  ::shutdown(to_native(handle), 2 /* SD_BOTH */);
  close_native(handle);
}

Socket connect_to(const std::string& host, std::uint16_t port, std::uint32_t timeout_milliseconds) {
  ensure_initialized();
  const native_handle handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle == kInvalid) {
    throw io_failure("cannot create a client socket");
  }
  Socket client(static_cast<std::intptr_t>(handle));

  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = ::htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &endpoint.sin_addr) != 1) {
    throw invalid_argument("connect host is not a valid IPv4 literal");
  }

  if (!set_non_blocking(handle)) {
    throw io_failure("cannot switch the client socket to non-blocking operation");
  }

  if (::connect(handle, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) != 0) {
#if defined(_WIN32)
    const int error = ::WSAGetLastError();
    const bool in_progress = error == WSAEWOULDBLOCK || error == WSAEINPROGRESS ||
                             error == WSAEINVAL || error == WSAENOTCONN;
#else
    const bool in_progress = errno == EINPROGRESS || errno == EWOULDBLOCK || errno == EINTR;
#endif
    if (!in_progress) {
      throw io_failure("coordinator connection was refused");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_milliseconds);
    for (;;) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      const auto budget = static_cast<std::uint32_t>(std::max<long long>(left.count(), 0));
      if (wait_ready(handle, Interest::Write, budget)) {
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        throw io_failure("coordinator connection timed out");
      }
    }
    int socket_error = 0;
#if defined(_WIN32)
    int length = sizeof(socket_error);
#else
    socklen_t length = sizeof(socket_error);
#endif
    if (::getsockopt(handle, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socket_error), &length) != 0) {
      throw io_failure("cannot determine the coordinator connection status");
    }
    if (socket_error != 0) {
      throw io_failure("coordinator connection failed");
    }
  }
  set_no_delay(handle);
  return client;
}

}  // namespace fabric_epoch::net
