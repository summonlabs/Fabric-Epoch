// Fabric Epoch 1.0.0 - Summon Software Labs
#include "fabric_epoch/server.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "fabric_epoch/error.hpp"
#include "fabric_epoch/protocol.hpp"
#include "fabric_epoch/version.hpp"
#include "socket.hpp"

namespace fabric_epoch {
namespace {

[[nodiscard]] SessionClosureReason classify_close(bool protocol_violation, bool server_stop) {
  if (protocol_violation) {
    return SessionClosureReason::ProtocolViolation;
  }
  if (server_stop) {
    return SessionClosureReason::ServerShutdown;
  }
  return SessionClosureReason::PeerDisconnect;
}

[[nodiscard]] FenceReason fence_reason_for(SessionClosureReason reason) noexcept {
  switch (reason) {
    case SessionClosureReason::ProtocolViolation:
      return FenceReason::SessionProtocolViolation;
    case SessionClosureReason::ServerShutdown:
      return FenceReason::Shutdown;
    default:
      return FenceReason::ProcessLoss;
  }
}

[[nodiscard]] std::uint16_t wire_code(ErrorCategory category) noexcept {
  return static_cast<std::uint16_t>(category);
}

/// The request broke the protocol: its sender is told and the session ends.
struct Refusal {
  std::uint16_t code = 0;
  std::string message;
};

/// The coordinator could not carry out or answer a well-formed request: its
/// sender is told and keeps its session. It did nothing that may be held
/// against its incarnation.
struct OwnFailure {
  std::uint16_t code = 0;
  std::string message;
};

/// Runs a step that depends on the coordinator alone.
template <typename Step>
auto on_own_side(Step&& step) {
  try {
    return step();
  } catch (const EpochError& error) {
    throw OwnFailure{wire_code(error.category()), error.what()};
  } catch (const std::exception& error) {
    throw OwnFailure{wire_code(ErrorCategory::InternalInvariant), error.what()};
  }
}

struct Answer {
  MessageType type = MessageType::Error;
  std::uint64_t epoch = 0;
  std::vector<std::byte> payload;
};

/// What the coordinator knows about one connection.
struct Session {
  SessionId id;
  std::optional<std::uint64_t> last_sequence;
  bool hello_seen = false;
  /// Holds one of the runtime's limits.max_sessions bindings.
  bool holds_slot = false;
  bool bound = false;
  SessionBinding binding;
};

}  // namespace

struct ListeningAddress::Impl {
  net::Listener listener;
};

ListeningAddress::ListeningAddress(const std::string& bind_address, std::uint16_t port,
                                   std::size_t backlog)
    : impl_(std::make_unique<Impl>()) {
  impl_->listener.bind_and_listen(bind_address, port, backlog);
}

ListeningAddress::~ListeningAddress() = default;
ListeningAddress::ListeningAddress(ListeningAddress&&) noexcept = default;
ListeningAddress& ListeningAddress::operator=(ListeningAddress&&) noexcept = default;

struct CoordinatorServer::Impl {
  struct SessionThread {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> finished;
  };

  /// An incarnation whose session is over while its fence is not durable yet.
  struct PendingFence {
    SessionBinding binding;
    SessionClosureReason reason = SessionClosureReason::PeerDisconnect;
  };

  EpochRuntime* runtime = nullptr;
  CoordinatorServerOptions options;
  net::Listener listener;

  /// Serialises start() and stop(): whoever calls stop() second returns when
  /// the first call has ended everything, not before.
  std::mutex lifecycle_mutex;
  bool started = false;
  bool stopped = false;

  std::atomic<bool> stop_now{false};
  std::atomic<bool> shutdown_flag{false};
  std::atomic<std::size_t> active_sessions{0};
  std::atomic<std::size_t> held_slots{0};
  std::atomic<std::uint64_t> sequence{1};

  std::thread accept_thread;
  mutable std::mutex mutex;
  std::condition_variable shutdown_cv;
  bool ended = false;
  std::vector<SessionThread> session_threads;
  std::vector<PendingFence> pending_fences;

  Impl(EpochRuntime& epoch_runtime, CoordinatorServerOptions server_options)
      : runtime(&epoch_runtime), options(std::move(server_options)) {
    if (options.product_version.empty()) {
      options.product_version = std::string(version_string);
    }
  }

  ~Impl() { stop(); }

  [[nodiscard]] std::uint64_t next_sequence() noexcept { return sequence.fetch_add(1); }

  void start(net::Listener taken) {
    const std::lock_guard<std::mutex> lifecycle(lifecycle_mutex);
    if (started || stopped) {
      throw invalid_argument("a coordinator server can be started only once");
    }
    listener = std::move(taken);
    accept_thread = std::thread([this]() { accept_loop(); });
    started = true;
  }

  void accept_loop() {
    while (!stop_now.load()) {
      net::Socket socket = listener.accept_one(options.io_wait_milliseconds);
      reap_finished_sessions();
      settle_pending_fences();
      if (!socket.valid()) {
        continue;
      }
      if (stop_now.load()) {
        break;
      }
      // Only this thread adds sessions, so the bound cannot be passed between
      // the check and the addition.
      if (active_sessions.load() >= options.limits.max_sessions) {
        refuse(socket);
        continue;
      }
      begin_session(std::move(socket));
    }
  }

  void begin_session(net::Socket socket) {
    active_sessions.fetch_add(1);
    try {
      auto finished = std::make_shared<std::atomic<bool>>(false);
      const std::lock_guard<std::mutex> lock(mutex);
      session_threads.reserve(session_threads.size() + 1);
      std::thread thread([this, owned = std::move(socket), finished]() mutable {
        serve(owned);
        active_sessions.fetch_sub(1);
        finished->store(true);
      });
      session_threads.push_back(SessionThread{std::move(thread), std::move(finished)});
    } catch (const std::exception&) {
      // No thread could be created: this peer is dropped, the others are kept.
      active_sessions.fetch_sub(1);
    }
  }

  /// Turns away a peer above limits.max_sessions. Its HELLO is read first,
  /// because closing a connection that holds unread data discards the answer.
  void refuse(net::Socket& socket) noexcept {
    MutationAttemptId request_id{};
    try {
      // A greeting that arrives after the connection was closed would make the
      // peer's system discard the reason, so a late one is waited for.
      constexpr std::uint32_t kGreetingBudgetMilliseconds = 2000;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kGreetingBudgetMilliseconds);
      bool readable = false;
      while (!readable && !stop_now.load() && std::chrono::steady_clock::now() < deadline) {
        readable = socket.wait_readable(options.io_wait_milliseconds);
      }
      Frame frame;
      if (readable && read_frame(socket, frame, kGreetingBudgetMilliseconds)) {
        request_id = MutationAttemptId::from_bytes(frame.header.request_id);
      }
    } catch (const std::exception&) {
      // It is refused with or without a well-formed HELLO.
    }
    (void)write_error(socket, request_id, wire_code(ErrorCategory::ResourceLimit),
                      "the coordinator already serves limits.max_sessions sessions");
    socket.close();
  }

  void reap_finished_sessions() {
    const std::lock_guard<std::mutex> lock(mutex);
    for (auto it = session_threads.begin(); it != session_threads.end();) {
      if (it->finished->load()) {
        it->thread.join();
        it = session_threads.erase(it);
      } else {
        ++it;
      }
    }
  }

  void stop() {
    const std::lock_guard<std::mutex> lifecycle(lifecycle_mutex);
    if (stopped) {
      return;
    }
    stop_now.store(true);
    if (accept_thread.joinable()) {
      accept_thread.join();
    }
    listener.close();
    std::vector<SessionThread> threads;
    {
      const std::lock_guard<std::mutex> lock(mutex);
      threads.swap(session_threads);
    }
    for (auto& entry : threads) {
      if (entry.thread.joinable()) {
        entry.thread.join();
      }
    }
    settle_pending_fences();
    {
      const std::lock_guard<std::mutex> lock(mutex);
      ended = true;
    }
    shutdown_cv.notify_all();
    stopped = true;
  }

  void request_shutdown() {
    {
      // The flag is updated under the same mutex the waiter uses so that a
      // request arriving between the predicate check and the wait cannot be
      // lost.
      const std::lock_guard<std::mutex> lock(mutex);
      shutdown_flag.store(true);
    }
    shutdown_cv.notify_all();
  }

  // ---- frame IO ----------------------------------------------------------

  /// The budget covers the frame as a whole: a peer that keeps sending single
  /// bytes runs out of it like one that stops.
  [[nodiscard]] bool read_frame(net::Socket& socket, Frame& frame, std::uint32_t budget_milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_milliseconds);
    const net::WhileWaiting while_waiting = [this, deadline]() {
      if (stop_now.load()) {
        throw io_failure("the coordinator is stopping");
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        throw protocol_violation("peer did not complete its frame within the receive budget");
      }
    };
    std::array<std::byte, frame_header_size> header{};
    if (!socket.recv_exact(header, while_waiting)) {
      return false;
    }
    const std::uint32_t length = peek_payload_length(header);
    if (length > options.limits.max_frame_payload) {
      throw resource_limit("declared frame payload exceeds limits.max_frame_payload");
    }
    std::vector<std::byte> payload(length);
    if (length != 0 && !socket.recv_exact(payload, while_waiting)) {
      throw io_failure("peer closed the connection in the middle of a frame payload");
    }
    frame = decode_frame(header, payload, options.limits);
    return true;
  }

  /// A peer that does not take its answer is bounded by the same budget.
  void send_bytes(net::Socket& socket, std::span<const std::byte> bytes) const {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(options.frame_receive_budget_milliseconds);
    socket.send_all(bytes, [deadline]() {
      if (std::chrono::steady_clock::now() >= deadline) {
        throw protocol_violation("peer did not take its answer within the budget");
      }
    });
  }

  /// Returns false when the peer could not be told, which ends the session.
  [[nodiscard]] bool write_error(net::Socket& socket, const MutationAttemptId& request_id,
                                 std::uint16_t code, std::string_view message) noexcept {
    try {
      const std::vector<std::byte> payload = encode_error(code, message, options.limits);
      const std::vector<std::byte> bytes = encode_frame(
          MessageType::Error, next_sequence(), runtime->current_epoch(), request_id, payload, options.limits);
      send_bytes(socket, bytes);
      return true;
    } catch (const std::exception&) {
      // The peer is already gone; the session is torn down by the caller.
      return false;
    }
  }

  // ---- incarnations of ended sessions ------------------------------------

  void release_slot(Session& session) noexcept {
    if (session.holds_slot) {
      session.holds_slot = false;
      held_slots.fetch_sub(1);
    }
  }

  [[nodiscard]] bool take_slot(Session& session) noexcept {
    if (!session.holds_slot) {
      if (held_slots.fetch_add(1) >= runtime->limits().max_sessions) {
        held_slots.fetch_sub(1);
        return false;
      }
      session.holds_slot = true;
    }
    return true;
  }

  /// Fences an incarnation that has no session. Returns false when the fence
  /// could not be made durable.
  [[nodiscard]] bool settle(const PendingFence& pending) noexcept {
    try {
      const FenceResult closure = runtime->close_session(pending.binding.id, pending.reason);
      if (closure.outcome != FenceOutcome::NoFenceRequired) {
        return true;
      }
      FenceWorkerRequest request;
      request.attempt = MutationAttemptId::generate();
      // An epoch that has advanced since then has ended the incarnation itself.
      request.expected_epoch = pending.binding.epoch;
      request.participant = pending.binding.participant;
      request.boot = pending.binding.boot;
      request.reason = fence_reason_for(pending.reason);
      (void)runtime->fence_worker(request);
      return true;
    } catch (const std::exception&) {
      return false;
    }
  }

  void remember(const PendingFence& pending) {
    const std::lock_guard<std::mutex> lock(mutex);
    pending_fences.push_back(pending);
  }

  /// Without this a worker whose fence failed once would stay current for good,
  /// although it is gone.
  void settle_pending_fences() {
    std::vector<PendingFence> due;
    {
      const std::lock_guard<std::mutex> lock(mutex);
      due.swap(pending_fences);
    }
    for (const PendingFence& pending : due) {
      if (!settle(pending)) {
        remember(pending);
      }
    }
  }

  /// A registration that got no session must not stay live: nothing would ever
  /// fence it. A replayed one belongs to whoever registered it.
  void withdraw(const SessionBinding& binding, const RegistrationResult& result,
                SessionClosureReason reason) {
    if (result.replayed) {
      return;
    }
    const PendingFence pending{binding, reason};
    if (!settle(pending)) {
      remember(pending);
    }
  }

  // ---- session -----------------------------------------------------------

  void serve(net::Socket& socket) noexcept {
    Session session;
    bool protocol_violation = false;
    try {
      session.id = SessionId::generate();
      protocol_violation = converse(socket, session);
    } catch (const std::exception&) {
      // The coordinator failed, not the peer.
    }
    if (session.bound) {
      // The closure result is deliberately not propagated to the peer: the
      // connection is already ending. The fencing decision is complete before
      // the socket is closed.
      const PendingFence closure{session.binding, classify_close(protocol_violation, stop_now.load())};
      try {
        (void)runtime->close_session(closure.binding.id, closure.reason);
      } catch (const std::exception&) {
        remember(closure);
      }
    }
    release_slot(session);
    socket.close();
  }

  /// Serves one peer until the session ends. Returns true when it ends because
  /// the peer broke the protocol.
  [[nodiscard]] bool converse(net::Socket& socket, Session& session) {
    while (!stop_now.load()) {
      if (!socket.wait_readable(options.io_wait_milliseconds)) {
        continue;
      }
      Frame frame;
      try {
        if (!read_frame(socket, frame, options.frame_receive_budget_milliseconds)) {
          return false;
        }
      } catch (const EpochError& error) {
        if (error.category() == ErrorCategory::IoFailure) {
          return false;
        }
        (void)write_error(socket, MutationAttemptId{}, wire_code(error.category()), error.what());
        return true;
      }
      const MutationAttemptId request_id = MutationAttemptId::from_bytes(frame.header.request_id);

      std::vector<std::byte> bytes;
      try {
        if (session.last_sequence.has_value() && frame.header.sequence <= *session.last_sequence) {
          throw Refusal{7, "frame sequence does not advance: the frame is a replay"};
        }
        session.last_sequence = frame.header.sequence;
        const std::optional<Answer> answer = decide(session, frame);
        if (!answer.has_value()) {
          request_shutdown();
          stop_now.store(true);
          return false;
        }
        bytes = on_own_side([&]() {
          return encode_frame(answer->type, next_sequence(), CoordinatorEpoch(answer->epoch), request_id,
                              answer->payload, options.limits);
        });
      } catch (const Refusal& refusal) {
        (void)write_error(socket, request_id, refusal.code, refusal.message);
        return true;
      } catch (const OwnFailure& failure) {
        if (!write_error(socket, request_id, failure.code, failure.message)) {
          return false;
        }
        continue;
      } catch (const EpochError& error) {
        // Only the request decoders throw this here.
        (void)write_error(socket, request_id, wire_code(error.category()), error.what());
        return true;
      }
      try {
        send_bytes(socket, bytes);
      } catch (const EpochError& error) {
        return error.category() == ErrorCategory::ProtocolViolation;
      }
    }
    return false;
  }

  /// Answers one request. Returns nothing for an orderly shutdown request,
  /// which has no answer.
  [[nodiscard]] std::optional<Answer> decide(Session& session, const Frame& frame) {
    if (!session.hello_seen && frame.header.type != MessageType::Hello) {
      throw Refusal{1, "first message must be HELLO"};
    }
    switch (frame.header.type) {
      case MessageType::Hello: {
        const HelloPayload hello = decode_hello(frame.payload, options.limits);
        if (hello.role.empty()) {
          throw malformed("HELLO carries an empty role");
        }
        session.hello_seen = true;
        return on_own_side([&]() {
          // One read, so that the epoch and the boot that established it match.
          const EpochState state = runtime->state();
          return Answer{MessageType::HelloAck, state.epoch.value(),
                        encode_hello_ack(state.epoch, state.coordinator_boot, session.id,
                                         options.product_version)};
        });
      }
      case MessageType::Shutdown: {
        require_no_reserved_bits(frame.payload, "shutdown request carries unsupported reserved bits");
        return std::nullopt;
      }
      case MessageType::RegisterParticipant: {
        if (session.bound) {
          throw Refusal{4, "session is already bound to a worker incarnation"};
        }
        const RegisterWireRequest wire = decode_register_request(frame.payload, options.limits);
        const RegistrationResult result = register_for(session, wire);
        if (!session.bound) {
          release_slot(session);
        }
        return on_own_side([&]() {
          return Answer{MessageType::RegisterAck, result.epoch.value(),
                        encode_register_result(result, options.limits)};
        });
      }
      case MessageType::ValidateAuthority: {
        const ValidateAuthorityRequest request = decode_validate_request(frame.payload, options.limits);
        return on_own_side([&]() {
          const AuthorityValidation validation = runtime->validate_authority(request);
          return Answer{MessageType::ValidateResult, validation.epoch.value(),
                        encode_validation(validation, options.limits)};
        });
      }
      case MessageType::FenceWorker: {
        const FenceWorkerRequest request = decode_fence_request(frame.payload, options.limits);
        return on_own_side([&]() {
          const FenceResult result = runtime->fence_worker(request);
          return Answer{MessageType::FenceAck, result.epoch.value(),
                        encode_fence_result(result, options.limits)};
        });
      }
      case MessageType::RevokeAuthority: {
        const RevokeAuthorityRequest request = decode_revoke_request(frame.payload, options.limits);
        return on_own_side([&]() {
          const RevokeResult result = runtime->revoke_authority(request);
          return Answer{MessageType::RevokeAck, result.epoch.value(),
                        encode_revoke_result(result, options.limits)};
        });
      }
      case MessageType::AdvanceEpoch: {
        const EpochAdvanceRequest request = decode_advance_request(frame.payload, options.limits);
        return on_own_side([&]() {
          const EpochAdvanceResult result = runtime->advance_epoch(request);
          return Answer{MessageType::AdvanceEpochAck, result.epoch.value(),
                        encode_advance_result(result, options.limits)};
        });
      }
      case MessageType::RetireParticipant: {
        const RetireParticipantRequest request = decode_retire_request(frame.payload, options.limits);
        return on_own_side([&]() {
          const RetireResult result = runtime->retire_participant(request);
          return Answer{MessageType::RetireAck, result.epoch.value(),
                        encode_retire_result(result, options.limits)};
        });
      }
      case MessageType::EpochStateRequest: {
        require_no_reserved_bits(frame.payload, "epoch state request carries unsupported reserved bits");
        return on_own_side([&]() {
          const EpochState state = runtime->state();
          return Answer{MessageType::EpochStateResponse, state.epoch.value(),
                        encode_epoch_state(state, options.limits)};
        });
      }
      case MessageType::QueryParticipant: {
        const ParticipantId participant = decode_query_participant(frame.payload, options.limits);
        return on_own_side([&]() {
          const std::uint64_t epoch = runtime->current_epoch().value();
          const std::optional<ParticipantView> view = runtime->query_participant(participant);
          if (!view.has_value()) {
            return Answer{MessageType::Error, epoch, encode_error(2, "unknown participant", options.limits)};
          }
          return Answer{MessageType::ParticipantState, epoch,
                        encode_participant_view(*view, options.limits)};
        });
      }
      case MessageType::SnapshotRequest: {
        require_no_reserved_bits(frame.payload, "snapshot request carries unsupported reserved bits");
        return on_own_side([&]() {
          const AuthoritySnapshot snapshot = runtime->snapshot();
          return Answer{MessageType::SnapshotResponse, snapshot.epoch.value(),
                        encode_snapshot_response(snapshot, options.limits)};
        });
      }
      case MessageType::ExplainRequest: {
        const ExplainRequestPayload request = decode_explain_request(frame.payload, options.limits);
        return on_own_side([&]() {
          const std::uint64_t epoch = runtime->current_epoch().value();
          const Explanation explanation = runtime->explain_authority(request.participant, request.boot);
          return Answer{MessageType::ExplainResponse, epoch, encode_explanation(explanation, options.limits)};
        });
      }
      default:
        throw Refusal{3, "message type is not accepted here"};
    }
  }

  /// Registers an incarnation and binds this session to it. Both happen or
  /// neither: an accepted incarnation always has the session that fences it.
  [[nodiscard]] RegistrationResult register_for(Session& session, const RegisterWireRequest& wire) {
    if (wire.session != session.id) {
      return on_own_side([&]() {
        return rejection(RegistrationOutcome::MalformedRequest,
                         Explanation(ExplanationCode::MalformedRequest)
                             .with("reason", "the session identifier is not the one of this connection"));
      });
    }
    // A stale request is still told so by the runtime, which changes nothing.
    if (!take_slot(session) && wire.request.expected_epoch == runtime->current_epoch()) {
      return on_own_side([&]() {
        return rejection(RegistrationOutcome::ResourceLimit,
                         Explanation(ExplanationCode::ResourceLimitReached).with("limit", "max_sessions"));
      });
    }
    const RegistrationResult result =
        on_own_side([&]() { return runtime->register_participant(wire.request); });
    if (result.outcome != RegistrationOutcome::Registered &&
        result.outcome != RegistrationOutcome::Idempotent) {
      return result;
    }
    SessionBinding candidate;
    candidate.id = session.id;
    candidate.participant = wire.request.participant;
    candidate.boot = wire.request.boot;
    candidate.incarnation = result.incarnation.value_or(IncarnationSequence(0));
    candidate.epoch = result.epoch;
    candidate.registration_generation = result.registration_generation.value_or(RegistrationGeneration(0));
    if (candidate.incarnation.is_zero()) {
      throw Refusal{5, "registration did not produce an incarnation sequence"};
    }
    bool bound = false;
    try {
      bound = on_own_side([&]() { return runtime->bind_session(candidate); });
    } catch (const OwnFailure&) {
      withdraw(candidate, result, SessionClosureReason::ExplicitClose);
      throw;
    }
    if (!bound) {
      withdraw(candidate, result, SessionClosureReason::ProtocolViolation);
      throw Refusal{6, "session could not be bound to the new incarnation"};
    }
    session.binding = candidate;
    session.bound = true;
    return result;
  }

  [[nodiscard]] RegistrationResult rejection(RegistrationOutcome outcome, Explanation explanation) const {
    const EpochState state = runtime->state();
    RegistrationResult result;
    result.outcome = outcome;
    result.epoch = state.epoch;
    result.coordinator_boot = state.coordinator_boot;
    result.explanation = std::move(explanation);
    return result;
  }

  static void require_no_reserved_bits(std::span<const std::byte> payload, const char* message) {
    detail::ByteReader reader(payload);
    const std::uint32_t reserved = reader.u32();
    reader.require_end();
    if (reserved != 0) {
      throw malformed(message);
    }
  }
};

CoordinatorServer::CoordinatorServer(EpochRuntime& runtime, CoordinatorServerOptions options)
    : impl_(std::make_unique<Impl>(runtime, std::move(options))) {}

CoordinatorServer::~CoordinatorServer() = default;

void CoordinatorServer::start() {
  net::Listener listener;
  listener.bind_and_listen(impl_->options.bind_address, impl_->options.port,
                           impl_->options.limits.listen_backlog);
  impl_->start(std::move(listener));
}

void CoordinatorServer::start(ListeningAddress address) {
  if (address.impl_ == nullptr || !address.impl_->listener.valid()) {
    throw invalid_argument("the listening address has already been used");
  }
  impl_->start(std::move(address.impl_->listener));
}

void CoordinatorServer::stop() { impl_->stop(); }

std::uint16_t CoordinatorServer::port() const { return impl_->listener.bound_port(); }

std::size_t CoordinatorServer::active_session_count() const { return impl_->active_sessions.load(); }

bool CoordinatorServer::shutdown_requested() const { return impl_->shutdown_flag.load(); }

void CoordinatorServer::wait_for_shutdown_request() {
  std::unique_lock<std::mutex> lock(impl_->mutex);
  impl_->shutdown_cv.wait(lock, [this]() { return impl_->shutdown_flag.load() || impl_->ended; });
}

}  // namespace fabric_epoch
