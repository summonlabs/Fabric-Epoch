// Fabric Epoch 1.0.0 - Summon Software Labs
#include "fabric_epoch/client.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "fabric_epoch/error.hpp"
#include "fabric_epoch/version.hpp"
#include "socket.hpp"

namespace fabric_epoch {
namespace {

[[nodiscard]] MutationAttemptId request_identifier() { return MutationAttemptId::generate(); }

/// Error code the coordinator answers a query for a participant it does not
/// know with.
constexpr std::uint16_t kUnknownParticipant = 2;

/// Longest time wait_for_disconnect() keeps the connection to itself.
constexpr std::uint32_t kIdleWaitMilliseconds = 50;

}  // namespace

struct CoordinatorClient::Impl {
  ClientOptions options;
  net::Socket socket;
  SessionId session;
  CoordinatorEpoch epoch;
  std::uint64_t sequence = 1;
  bool hello_done = false;
  std::optional<std::uint64_t> last_received_sequence;

  // The connection belongs to the thread that holds the client's mutex. Other
  // threads never touch it; they raise one of these instead.
  /// close() calls under way: whatever holds the connection gives up.
  std::atomic<int> closing{0};
  /// Raised by close() and request_shutdown(): releases wait_for_disconnect().
  std::atomic<std::uint64_t> wait_releases{0};

  explicit Impl(ClientOptions client_options) : options(std::move(client_options)) {}

  void ensure_connected() const {
    if (!socket.valid()) {
      throw io_failure("client is not connected to a coordinator");
    }
  }

  void ensure_hello() const {
    if (!hello_done) {
      throw protocol_violation("HELLO must complete before any other request");
    }
  }

  [[nodiscard]] net::WhileWaiting until_closed() const {
    return [this]() {
      if (closing.load() != 0) {
        throw io_failure("the client was closed while a call was under way");
      }
    };
  }

  /// Reads one response frame. Returns false when the peer closed the
  /// connection before a frame started arriving.
  [[nodiscard]] bool receive(Frame& frame, const net::WhileWaiting& while_waiting) {
    std::array<std::byte, frame_header_size> header{};
    if (!socket.recv_exact(header, while_waiting)) {
      return false;
    }
    const std::uint32_t length = peek_payload_length(header);
    if (length > options.limits.max_frame_payload) {
      throw resource_limit("declared response payload exceeds limits.max_frame_payload");
    }
    std::vector<std::byte> payload(length);
    if (length != 0 && !socket.recv_exact(payload, while_waiting)) {
      throw io_failure("coordinator closed the connection in the middle of a frame payload");
    }
    frame = decode_frame(header, payload, options.limits);
    if (last_received_sequence.has_value() && frame.header.sequence <= *last_received_sequence) {
      throw protocol_violation("the frame sequence of the coordinator does not advance");
    }
    last_received_sequence = frame.header.sequence;
    return true;
  }

  void send(MessageType type, const MutationAttemptId& request_id, std::span<const std::byte> payload) {
    ensure_connected();
    // A request that cannot be encoded leaves the connection as it was.
    const std::vector<std::byte> bytes =
        encode_frame(type, sequence++, epoch, request_id, payload, options.limits);
    try {
      socket.send_all(std::span<const std::byte>(bytes), until_closed());
    } catch (...) {
      socket.close();
      throw;
    }
  }

  /// Sends one request and returns its answer: a frame of the expected type or
  /// an ERROR frame. When the exchange fails, or something else than the answer
  /// arrives, the connection is closed: a later call would otherwise take what
  /// is still under way for its own answer.
  [[nodiscard]] Frame exchange_any(MessageType request_type, MessageType expected_type,
                                   const MutationAttemptId& request_id,
                                   std::span<const std::byte> payload) {
    send(request_type, request_id, payload);
    try {
      Frame frame;
      if (!receive(frame, until_closed())) {
        throw io_failure("coordinator closed the connection before responding");
      }
      if (frame.header.type != MessageType::Error && frame.header.type != expected_type) {
        throw protocol_violation(std::string("unexpected response type ") +
                                 std::string(to_string(frame.header.type)));
      }
      if (frame.header.request_id != request_id.bytes()) {
        // An ERROR without an identifier refuses the connection as a whole: the
        // coordinator could not read what it received.
        if (frame.header.type != MessageType::Error ||
            !MutationAttemptId::from_bytes(frame.header.request_id).is_nil()) {
          throw protocol_violation("the coordinator answered another request");
        }
        throw protocol_violation("coordinator refused the connection: " +
                                 decode_error(frame.payload, options.limits).message);
      }
      return frame;
    } catch (...) {
      socket.close();
      throw;
    }
  }

  [[nodiscard]] Frame exchange(MessageType request_type, MessageType expected_type,
                               const MutationAttemptId& request_id,
                               std::span<const std::byte> payload) {
    Frame frame = exchange_any(request_type, expected_type, request_id, payload);
    if (frame.header.type == MessageType::Error) {
      throw rejected(frame);
    }
    return frame;
  }

  [[nodiscard]] EpochError rejected(const Frame& frame) const {
    const ErrorPayload error = decode_error(frame.payload, options.limits);
    return EpochError(ErrorCategory::ProtocolViolation, "coordinator rejected the request: " + error.message);
  }
};

CoordinatorClient::CoordinatorClient(ClientOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

CoordinatorClient::~CoordinatorClient() = default;

void CoordinatorClient::connect() {
  std::lock_guard<std::mutex> lock(mutex_);
  net::ensure_initialized();
  impl_->socket = net::connect_to(impl_->options.host, impl_->options.port,
                                  impl_->options.connect_timeout_milliseconds);
  impl_->hello_done = false;
  impl_->sequence = 1;
  impl_->last_received_sequence.reset();
}

void CoordinatorClient::close() {
  // Raised before the mutex is taken: a call that waits for the coordinator
  // holds it and gives up on this.
  impl_->closing.fetch_add(1);
  impl_->wait_releases.fetch_add(1);
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->socket.close();
  impl_->hello_done = false;
  impl_->closing.fetch_sub(1);
}

bool CoordinatorClient::connected() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return impl_->socket.valid();
}

HelloAckPayload CoordinatorClient::hello(std::string_view role) {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::vector<std::byte> payload = encode_hello(version_string, role);
  const Frame frame = impl_->exchange_any(MessageType::Hello, MessageType::HelloAck, request_identifier(),
                                          std::span<const std::byte>(payload));
  if (frame.header.type == MessageType::Error) {
    const ErrorPayload error = decode_error(frame.payload, impl_->options.limits);
    throw EpochError(ErrorCategory::ProtocolViolation, "HELLO rejected: " + error.message);
  }
  HelloAckPayload ack = decode_hello_ack(frame.payload, impl_->options.limits);
  impl_->session = ack.session;
  impl_->epoch = ack.epoch;
  impl_->hello_done = true;
  return ack;
}

RegistrationResult CoordinatorClient::register_participant(const RegisterParticipantRequest& request,
                                                           const SessionId& session) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload =
      encode_register_request(request, session, impl_->options.limits);
  const Frame frame =
      impl_->exchange(MessageType::RegisterParticipant, MessageType::RegisterAck,
                      request.attempt, std::span<const std::byte>(payload));
  return decode_register_result(frame.payload, impl_->options.limits);
}

AuthorityValidation CoordinatorClient::validate_authority(const ValidateAuthorityRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_validate_request(request, impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::ValidateAuthority, MessageType::ValidateResult,
                                      request_identifier(), std::span<const std::byte>(payload));
  return decode_validation(frame.payload, impl_->options.limits);
}

FenceResult CoordinatorClient::fence_worker(const FenceWorkerRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_fence_request(request, impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::FenceWorker, MessageType::FenceAck,
                                      request.attempt, std::span<const std::byte>(payload));
  return decode_fence_result(frame.payload, impl_->options.limits);
}

RevokeResult CoordinatorClient::revoke_authority(const RevokeAuthorityRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_revoke_request(request, impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::RevokeAuthority, MessageType::RevokeAck,
                                      request.attempt, std::span<const std::byte>(payload));
  return decode_revoke_result(frame.payload, impl_->options.limits);
}

RetireResult CoordinatorClient::retire_participant(const RetireParticipantRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_retire_request(request, impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::RetireParticipant, MessageType::RetireAck,
                                      request.attempt, std::span<const std::byte>(payload));
  return decode_retire_result(frame.payload, impl_->options.limits);
}

EpochAdvanceResult CoordinatorClient::advance_epoch(const EpochAdvanceRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_advance_request(request, impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::AdvanceEpoch, MessageType::AdvanceEpochAck,
                                      request.attempt, std::span<const std::byte>(payload));
  EpochAdvanceResult result = decode_advance_result(frame.payload, impl_->options.limits);
  impl_->epoch = result.epoch;
  return result;
}

EpochState CoordinatorClient::epoch_state() {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_snapshot_request(impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::EpochStateRequest, MessageType::EpochStateResponse,
                                      request_identifier(), std::span<const std::byte>(payload));
  EpochState state = decode_epoch_state(frame.payload, impl_->options.limits);
  impl_->epoch = state.epoch;
  return state;
}

std::optional<ParticipantView> CoordinatorClient::query_participant(const ParticipantId& participant) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_query_participant(participant, impl_->options.limits);
  const Frame frame = impl_->exchange_any(MessageType::QueryParticipant, MessageType::ParticipantState,
                                          request_identifier(), std::span<const std::byte>(payload));
  if (frame.header.type == MessageType::Error) {
    // Only this one error says that the participant does not exist.
    if (decode_error(frame.payload, impl_->options.limits).code == kUnknownParticipant) {
      return std::nullopt;
    }
    throw impl_->rejected(frame);
  }
  return decode_participant_view(frame.payload, impl_->options.limits);
}

AuthoritySnapshot CoordinatorClient::snapshot() {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_snapshot_request(impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::SnapshotRequest, MessageType::SnapshotResponse,
                                      request_identifier(), std::span<const std::byte>(payload));
  return decode_snapshot_response(frame.payload, impl_->options.limits);
}

Explanation CoordinatorClient::explain(const ParticipantId& participant, const WorkerBootId& boot) {
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload =
      encode_explain_request(participant, boot, impl_->options.limits);
  const Frame frame = impl_->exchange(MessageType::ExplainRequest, MessageType::ExplainResponse,
                                      request_identifier(), std::span<const std::byte>(payload));
  return decode_explanation(frame.payload, impl_->options.limits);
}

void CoordinatorClient::request_shutdown() {
  impl_->wait_releases.fetch_add(1);
  std::lock_guard<std::mutex> lock(mutex_);
  impl_->ensure_hello();
  const std::vector<std::byte> payload = encode_snapshot_request(impl_->options.limits);
  impl_->send(MessageType::Shutdown, request_identifier(), std::span<const std::byte>(payload));
  impl_->socket.close();
}

void CoordinatorClient::wait_for_disconnect() {
  // The loop itself never gives up on its own, so an idle but healthy session
  // is not mistaken for a disconnect.
  Impl& impl = *impl_;
  const std::uint64_t releases = impl.wait_releases.load();
  const auto released = [&impl, releases]() { return impl.wait_releases.load() != releases; };
  for (;;) {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      if (released() || !impl.socket.valid()) {
        return;
      }
      if (impl.socket.wait_readable(kIdleWaitMilliseconds)) {
        try {
          Frame frame;
          const bool open = impl.receive(frame, [&released]() {
            if (released()) {
              throw io_failure("the wait for the disconnect was released");
            }
          });
          if (!open) {
            impl.socket.close();
            return;
          }
        } catch (const EpochError&) {
          if (released()) {
            return;
          }
          impl.socket.close();
          throw;
        }
      }
    }
    // The connection is shared: a call that waits for it gets its turn.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

}  // namespace fabric_epoch
