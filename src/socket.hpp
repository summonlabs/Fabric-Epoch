// Fabric Epoch 1.0.0 - Summon Software Labs
// Internal blocking socket helpers with deterministic shutdown behaviour.
// Not installed.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

namespace fabric_epoch::net {

/// Initializes the platform socket layer once per process.
void ensure_initialized();

/// Asked every time a transfer has to wait for the peer, at least once per wait
/// slice. It gives up by throwing. That is how the owning thread observes a
/// deadline or a stop request without another thread touching the handle.
using WhileWaiting = std::function<void()>;

/// RAII socket handle. Move-only; closing is idempotent. Every connection is
/// non-blocking: a transfer never blocks outside its bounded wait slices.
class Socket {
 public:
  Socket() = default;
  explicit Socket(std::intptr_t handle) noexcept : handle_(handle) {}
  ~Socket();

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  Socket(Socket&& other) noexcept;
  Socket& operator=(Socket&& other) noexcept;

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] std::intptr_t native() const noexcept { return handle_; }

  /// Idempotent close: ends the connection in both directions, then closes.
  /// Only the thread that owns the socket may call it.
  void close() noexcept;

  /// Releases ownership of the handle without closing it.
  [[nodiscard]] std::intptr_t release() noexcept;

  /// Sends every byte. Throws EpochError(IoFailure) when the peer is gone.
  void send_all(std::span<const std::byte> data, const WhileWaiting& while_waiting);

  /// Reads exactly the requested number of bytes. Returns false when the peer
  /// closed or reset the connection before any byte of this read arrived.
  /// Throws EpochError(IoFailure) when the connection ended within the read.
  [[nodiscard]] bool recv_exact(std::span<std::byte> data, const WhileWaiting& while_waiting);

  /// Waits until the socket is readable or the budget expires. Returns true
  /// when readable (data, close or a socket error, which the next read then
  /// reports), false on timeout. Never blocks beyond the
  /// budget, which is what lets an owning thread observe a stop request.
  [[nodiscard]] bool wait_readable(std::uint32_t timeout_milliseconds);

 private:
  std::intptr_t handle_ = -1;
};

/// Listening socket bound to a loopback or explicitly supplied address.
class Listener {
 public:
  Listener() = default;
  ~Listener();

  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;
  Listener(Listener&& other) noexcept;
  Listener& operator=(Listener&& other) noexcept;

  /// Binds and starts listening. Throws EpochError(IoFailure) on failure.
  void bind_and_listen(const std::string& address, std::uint16_t port, std::size_t backlog);

  /// Waits up to the supplied budget for an inbound connection. Returns an
  /// invalid Socket on timeout and after a failed accept. The caller observes its own stop flag between
  /// calls, so the listener handle is only ever touched by its owning thread.
  [[nodiscard]] Socket accept_one(std::uint32_t wait_milliseconds);

  void shutdown() noexcept;
  void close() noexcept;

  [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }
  [[nodiscard]] bool valid() const noexcept { return handle_ != -1; }

 private:
  std::intptr_t handle_ = -1;
  std::uint16_t bound_port_ = 0;
};

/// Connects to host:port within the supplied budget. Throws EpochError on
/// timeout or refusal. The budget is product logic: exceeding it produces an
/// explicit structured failure, never a silent hang.
[[nodiscard]] Socket connect_to(const std::string& host, std::uint16_t port,
                                std::uint32_t timeout_milliseconds);

}  // namespace fabric_epoch::net
