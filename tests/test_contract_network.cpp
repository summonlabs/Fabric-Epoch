// Fabric Epoch 1.0.0 - Summon Software Labs
// What a connection may rely on: sessions, limits, budgets and the three
// programs, exercised over real loopback sockets.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "fabric_epoch/client.hpp"
#include "fabric_epoch/error.hpp"
#include "fabric_epoch/server.hpp"
#include "test_support.hpp"

// Present only when the programs are built.
#if __has_include("test_executables.hpp")
#include "test_executables.hpp"
#define FE_HAVE_PROGRAMS 1
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#if defined(_MSC_VER)
// See src/socket.cpp: the finding is inside this system header.
#pragma warning(push)
#pragma warning(disable : 6101)
#endif
#include <ws2tcpip.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>
#endif

namespace fe = fabric_epoch;
using namespace fe_test;

namespace {

#if defined(_WIN32)
using RawHandle = SOCKET;
constexpr RawHandle kNoSocket = INVALID_SOCKET;
using Length = int;
constexpr int kRawSendFlags = 0;
#else
using RawHandle = int;
constexpr RawHandle kNoSocket = -1;
using Length = socklen_t;
constexpr int kRawSendFlags = MSG_NOSIGNAL;
#endif

/// Waits for something that has to happen. If it never does, the test hangs,
/// which is how this repository reports it.
void wait_for(const std::function<bool()>& condition) {
  while (!condition()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

/// A plain blocking socket that sends and expects exactly what a test says.
class Raw {
 public:
  Raw() = default;
  explicit Raw(RawHandle handle) : handle_(handle) {}
  ~Raw() { close(); }
  Raw(const Raw&) = delete;
  Raw& operator=(const Raw&) = delete;
  Raw(Raw&& other) noexcept : handle_(other.handle_) { other.handle_ = kNoSocket; }

  static Raw create() {
#if defined(_WIN32)
    static const bool ready = []() {
      WSADATA data{};
      return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    FE_REQUIRE(ready);
#endif
    Raw raw(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    FE_REQUIRE(raw.handle_ != kNoSocket);
    return raw;
  }

  static sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(port);
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return endpoint;
  }

  static Raw connect(std::uint16_t port, int receive_buffer = 0) {
    Raw raw = create();
    if (receive_buffer != 0) {
      ::setsockopt(raw.handle_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receive_buffer),
                   sizeof(receive_buffer));
    }
    const sockaddr_in endpoint = loopback(port);
    FE_REQUIRE(::connect(raw.handle_, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) == 0);
    return raw;
  }

  /// Takes a loopback port and returns it.
  std::uint16_t bind() {
    const sockaddr_in endpoint = loopback(0);
    FE_REQUIRE(::bind(handle_, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) == 0);
    sockaddr_in actual{};
    Length length = sizeof(actual);
    FE_REQUIRE(::getsockname(handle_, reinterpret_cast<sockaddr*>(&actual), &length) == 0);
    return ntohs(actual.sin_port);
  }

  void listen() { FE_REQUIRE(::listen(handle_, 4) == 0); }
  Raw accept() {
    Raw peer(::accept(handle_, nullptr, nullptr));
    FE_REQUIRE(peer.handle_ != kNoSocket);
    return peer;
  }

  /// False when the other side has ended the connection.
  bool send(const std::vector<std::byte>& bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto sent = ::send(handle_, reinterpret_cast<const char*>(bytes.data() + offset),
                               static_cast<Length>(bytes.size() - offset), kRawSendFlags);
      if (sent <= 0) {
        return false;
      }
      offset += static_cast<std::size_t>(sent);
    }
    return true;
  }

  /// Reads until the buffer is full; false when the connection ended before.
  bool read(std::vector<std::byte>& bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto got = ::recv(handle_, reinterpret_cast<char*>(bytes.data() + offset),
                              static_cast<Length>(bytes.size() - offset), 0);
      if (got <= 0) {
        return false;
      }
      offset += static_cast<std::size_t>(got);
    }
    return true;
  }

  /// True once the other side has ended the connection; reads what is there.
  bool ended() {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(handle_, &readable);
    timeval none{};
    if (::select(static_cast<int>(handle_) + 1, &readable, nullptr, nullptr, &none) <= 0) {
      return false;
    }
    char buffer[512];
    return ::recv(handle_, buffer, sizeof(buffer), 0) <= 0;
  }

  std::optional<fe::Frame> read_frame() {
    std::vector<std::byte> header(fe::frame_header_size);
    if (!read(header)) {
      return std::nullopt;
    }
    std::vector<std::byte> payload(fe::peek_payload_length(header));
    if (!read(payload)) {
      return std::nullopt;
    }
    return fe::decode_frame(header, payload, fe::default_limits());
  }

  void close() {
    if (handle_ != kNoSocket) {
#if defined(_WIN32)
      ::shutdown(handle_, SD_BOTH);
      ::closesocket(handle_);
#else
      ::shutdown(handle_, SHUT_RDWR);
      ::close(handle_);
#endif
      handle_ = kNoSocket;
    }
  }

 private:
  RawHandle handle_ = kNoSocket;
};

std::vector<std::byte> frame(fe::MessageType type, std::uint64_t sequence, const std::vector<std::byte>& payload,
                             const fe::MutationAttemptId& id = fe::MutationAttemptId::generate()) {
  return fe::encode_frame(type, sequence, fe::CoordinatorEpoch(1), id, payload, fe::default_limits());
}

std::vector<std::byte> empty_request() { return fe::encode_snapshot_request(fe::default_limits()); }

/// Says HELLO and returns the session of the connection.
fe::SessionId greet(Raw& peer) {
  FE_REQUIRE(peer.send(frame(fe::MessageType::Hello, 1, fe::encode_hello("1.0.0", "raw"))));
  const std::optional<fe::Frame> answer = peer.read_frame();
  FE_REQUIRE(answer.has_value());
  FE_REQUIRE_EQ(answer->header.type, fe::MessageType::HelloAck);
  return fe::decode_hello_ack(answer->payload, fe::default_limits()).session;
}

/// A coordinator inside this process.
struct Coordinator {
  RuntimeFixture storage;
  fe::EpochRuntime runtime;
  fe::CoordinatorServer server;

  explicit Coordinator(const std::function<void(fe::EpochRuntimeOptions&)>& change_runtime = {},
                       const std::function<void(fe::CoordinatorServerOptions&)>& change_server = {})
      : runtime(make_runtime_options(storage, change_runtime)),
        server(runtime, make_server_options(change_server)) {
    server.start();
  }

  static fe::EpochRuntimeOptions make_runtime_options(
      const RuntimeFixture& storage, const std::function<void(fe::EpochRuntimeOptions&)>& change) {
    fe::EpochRuntimeOptions options = runtime_options(storage);
    if (change) {
      change(options);
    }
    return options;
  }
  static fe::CoordinatorServerOptions make_server_options(
      const std::function<void(fe::CoordinatorServerOptions&)>& change) {
    fe::CoordinatorServerOptions options;
    options.io_wait_milliseconds = 20;
    if (change) {
      change(options);
    }
    return options;
  }

  /// Fills the runtime so that one snapshot takes about 100 bytes for each.
  void populate(int count) {
    std::vector<fe::RegisterParticipantRequest> requests;
    for (int index = 0; index < count; ++index) {
      requests.push_back(registration_request("publisher.population" + std::to_string(index),
                                              fe::WorkerBootId::generate(), runtime.current_epoch()));
    }
    for (const auto& result : runtime.register_participants(requests)) {
      FE_REQUIRE_EQ(result.outcome, fe::RegistrationOutcome::Registered);
    }
  }

  /// Makes every durable write fail: the image cannot replace a directory.
  void break_store() {
    std::filesystem::rename(storage.store_path, storage.directory.file("aside"));
    std::filesystem::create_directory(storage.store_path);
  }
  void repair_store() {
    std::filesystem::remove(storage.store_path);
    std::filesystem::rename(storage.directory.file("aside"), storage.store_path);
  }
};

/// One connected client and what it has registered.
struct Worker {
  fe::CoordinatorClient client;
  fe::HelloAckPayload hello;
  fe::RegisterParticipantRequest request;
  fe::RegistrationResult result;

  explicit Worker(std::uint16_t port, fe::Limits limits = fe::default_limits())
      : client(fe::ClientOptions{"127.0.0.1", port, limits, 5000}) {
    client.connect();
    hello = client.hello("test");
  }

  void enroll(const std::string& name, std::optional<fe::ScopeSet> scopes = std::nullopt) {
    request = registration_request(name, fe::WorkerBootId::generate(), hello.epoch, std::move(scopes));
    result = client.register_participant(request, hello.session);
  }

  [[nodiscard]] fe::ValidateAuthorityRequest claim() const {
    fe::ValidateAuthorityRequest claim;
    claim.token = token_for(result, request.participant, request.boot);
    claim.scope = request.scopes.scopes().front();
    return claim;
  }
};

/// Plays a coordinator that answers HELLO correctly and leaves the rest to the
/// test. The client under test runs on the calling thread.
class FakeCoordinator {
 public:
  explicit FakeCoordinator(std::function<void(Raw&)> after_hello) : listener_(Raw::create()) {
    port_ = listener_.bind();
    listener_.listen();
    thread_ = std::thread([this, after_hello = std::move(after_hello)]() {
      Raw peer = listener_.accept();
      const std::optional<fe::Frame> hello = peer.read_frame();
      if (hello.has_value()) {
        peer.send(frame(fe::MessageType::HelloAck, 1,
                        fe::encode_hello_ack(fe::CoordinatorEpoch(1), fe::CoordinatorBootId::generate(),
                                             fe::SessionId::generate(), "1.0.0"),
                        fe::MutationAttemptId::from_bytes(hello->header.request_id)));
        after_hello(peer);
      }
    });
  }
  ~FakeCoordinator() { thread_.join(); }
  FakeCoordinator(const FakeCoordinator&) = delete;
  FakeCoordinator& operator=(const FakeCoordinator&) = delete;

  [[nodiscard]] std::uint16_t port() const { return port_; }

 private:
  Raw listener_;
  std::uint16_t port_ = 0;
  std::thread thread_;
};

/// The message of the error a call reports; the test fails if it reports none.
std::string error_of(const std::function<void()>& call) {
  try {
    call();
  } catch (const fe::EpochError& error) {
    return error.what();
  }
  FE_REQUIRE_MSG(false, "the call reported no error");
  return {};
}

}  // namespace

// ---- sessions, fences and their reasons -----------------------------------

FE_TEST(contract_network, a_worker_with_many_scopes_keeps_its_registration) {
  Coordinator coordinator;
  fe::ScopeSet scopes;
  for (int index = 0; index < 32; ++index) {
    FE_REQUIRE(scopes.insert(
        scope(fe::ScopeKind::Entity, "rack-" + std::to_string(100 + index) + ".leaf-switch.port-group"), 32));
  }
  Worker worker(coordinator.server.port());
  worker.enroll("publisher.many", scopes);
  FE_REQUIRE_EQ(worker.result.outcome, fe::RegistrationOutcome::Registered);
  FE_REQUIRE_EQ(worker.client.validate_authority(worker.claim()).code, fe::AuthorityValidationCode::Current);
  FE_REQUIRE(coordinator.runtime.list_fences().empty());
}

FE_TEST(contract_network, an_answer_above_the_frame_bound_keeps_the_session) {
  Coordinator coordinator({}, [](fe::CoordinatorServerOptions& options) {
    options.limits.max_frame_payload = 2048;
    options.limits.max_request_size = 2048;
  });
  coordinator.populate(60);
  Worker worker(coordinator.server.port());
  worker.enroll("publisher.inspector");
  FE_REQUIRE_EQ(worker.result.outcome, fe::RegistrationOutcome::Registered);
  const std::string error = error_of([&]() { (void)worker.client.snapshot(); });
  FE_REQUIRE_MSG(error.find("max_frame_payload") != std::string::npos, error);
  FE_REQUIRE_EQ(worker.client.validate_authority(worker.claim()).code, fe::AuthorityValidationCode::Current);
  FE_REQUIRE(coordinator.runtime.list_fences().empty());
}

FE_TEST(contract_network, a_failed_commit_is_not_held_against_the_worker) {
  Coordinator coordinator;
  coordinator.populate(1);
  Worker worker(coordinator.server.port());
  worker.enroll("publisher.healthy");
  fe::RetireParticipantRequest retire;
  retire.attempt = fe::MutationAttemptId::generate();
  retire.expected_epoch = worker.hello.epoch;
  retire.participant = participant("publisher.population0");

  coordinator.break_store();
  (void)error_of([&]() { (void)worker.client.retire_participant(retire); });
  coordinator.repair_store();

  // Neither the connection nor the incarnation has suffered, and nothing was
  // acknowledged that is not durable.
  FE_REQUIRE_EQ(worker.client.validate_authority(worker.claim()).code, fe::AuthorityValidationCode::Current);
  FE_REQUIRE(!coordinator.runtime.query_participant(retire.participant)->retired);
  FE_REQUIRE_EQ(worker.client.retire_participant(retire).outcome, fe::RetireOutcome::Retired);
}

FE_TEST(contract_network, a_fence_that_failed_at_session_loss_is_made_up_for) {
  Coordinator coordinator;
  Worker worker(coordinator.server.port());
  worker.enroll("publisher.lost");
  FE_REQUIRE_EQ(worker.result.outcome, fe::RegistrationOutcome::Registered);

  coordinator.break_store();
  worker.client.close();
  wait_for([&]() { return coordinator.server.active_session_count() == 0; });
  FE_REQUIRE_EQ(coordinator.runtime.validate_authority(worker.claim()).code,
                fe::AuthorityValidationCode::Current);
  coordinator.repair_store();
  wait_for([&]() {
    return coordinator.runtime.validate_authority(worker.claim()).code ==
           fe::AuthorityValidationCode::StaleWorkerBoot;
  });
  const std::vector<fe::FenceRecord> fences = coordinator.runtime.list_fences();
  FE_REQUIRE_EQ(fences.size(), std::size_t{1});
  FE_REQUIRE_EQ(fences.front().reason, fe::FenceReason::ProcessLoss);
}

FE_TEST(contract_network, a_peer_that_vanishes_within_a_frame_is_a_process_loss) {
  Coordinator coordinator;
  Raw peer = Raw::connect(coordinator.server.port());
  const fe::SessionId session = greet(peer);
  const fe::RegisterParticipantRequest request = registration_request(
      "publisher.vanishing", fe::WorkerBootId::generate(), coordinator.runtime.current_epoch());
  FE_REQUIRE(peer.send(frame(fe::MessageType::RegisterParticipant, 2,
                             fe::encode_register_request(request, session, fe::default_limits()))));
  const std::optional<fe::Frame> ack = peer.read_frame();
  FE_REQUIRE(ack.has_value());
  FE_REQUIRE_EQ(ack->header.type, fe::MessageType::RegisterAck);

  std::vector<std::byte> half = frame(fe::MessageType::EpochStateRequest, 3, empty_request());
  half.resize(fe::frame_header_size);
  FE_REQUIRE(peer.send(half));
  peer.close();
  wait_for([&]() { return coordinator.server.active_session_count() == 0; });
  const std::vector<fe::FenceRecord> fences = coordinator.runtime.list_fences();
  FE_REQUIRE_EQ(fences.size(), std::size_t{1});
  FE_REQUIRE_EQ(fences.front().reason, fe::FenceReason::ProcessLoss);
}

FE_TEST(contract_network, a_registration_names_the_session_of_its_connection) {
  Coordinator coordinator;
  Worker owner(coordinator.server.port());
  Worker other(coordinator.server.port());
  const fe::RegisterParticipantRequest request = registration_request(
      "publisher.borrowed", fe::WorkerBootId::generate(), coordinator.runtime.current_epoch());
  FE_REQUIRE_EQ(other.client.register_participant(request, owner.hello.session).outcome,
                fe::RegistrationOutcome::MalformedRequest);
  FE_REQUIRE(!coordinator.runtime.query_participant(request.participant).has_value());
  // The connection stays usable under its own session.
  FE_REQUIRE_EQ(other.client.register_participant(request, other.hello.session).outcome,
                fe::RegistrationOutcome::Registered);
}

FE_TEST(contract_network, a_replayed_frame_ends_the_session) {
  Coordinator coordinator;
  Raw peer = Raw::connect(coordinator.server.port());
  (void)greet(peer);
  const std::vector<std::byte> request = frame(fe::MessageType::EpochStateRequest, 2, empty_request());
  FE_REQUIRE(peer.send(request));
  const std::optional<fe::Frame> first = peer.read_frame();
  FE_REQUIRE(first.has_value());
  FE_REQUIRE_EQ(first->header.type, fe::MessageType::EpochStateResponse);
  FE_REQUIRE(peer.send(request));
  const std::optional<fe::Frame> second = peer.read_frame();
  FE_REQUIRE(second.has_value());
  FE_REQUIRE_EQ(second->header.type, fe::MessageType::Error);
  FE_REQUIRE(!peer.read_frame().has_value());
}

FE_TEST(contract_network, a_malformed_shutdown_does_not_stop_the_coordinator) {
  Coordinator coordinator;
  Raw peer = Raw::connect(coordinator.server.port());
  (void)greet(peer);
  FE_REQUIRE(peer.send(frame(fe::MessageType::Shutdown, 2, std::vector<std::byte>(9, std::byte{0x5A}))));
  const std::optional<fe::Frame> answer = peer.read_frame();
  FE_REQUIRE_MSG(answer.has_value(), "the malformed request was not refused");
  FE_REQUIRE_EQ(answer->header.type, fe::MessageType::Error);
  FE_REQUIRE(!coordinator.server.shutdown_requested());
  Worker still_served(coordinator.server.port());
  still_served.client.request_shutdown();
  coordinator.server.wait_for_shutdown_request();
}

// ---- limits and budgets ----------------------------------------------------

FE_TEST(contract_network, a_registration_above_the_session_bound_leaves_nothing_live) {
  Coordinator coordinator([](fe::EpochRuntimeOptions& options) { options.limits.max_sessions = 1; });
  Worker first(coordinator.server.port());
  first.enroll("publisher.first");
  FE_REQUIRE_EQ(first.result.outcome, fe::RegistrationOutcome::Registered);
  Worker second(coordinator.server.port());
  second.enroll("publisher.second");
  FE_REQUIRE_EQ(second.result.outcome, fe::RegistrationOutcome::ResourceLimit);
  FE_REQUIRE_EQ(coordinator.runtime.state().active_worker_count, std::size_t{1});

  // The refusal cost the second worker nothing: it registers the same
  // incarnation once there is room.
  first.client.close();
  wait_for([&]() { return coordinator.server.active_session_count() == 1; });
  FE_REQUIRE_EQ(second.client.register_participant(second.request, second.hello.session).outcome,
                fe::RegistrationOutcome::Registered);
}

FE_TEST(contract_network, connections_above_the_session_bound_are_refused_with_the_reason) {
  Coordinator coordinator({}, [](fe::CoordinatorServerOptions& options) { options.limits.max_sessions = 2; });
  Worker first(coordinator.server.port());
  auto second = std::make_unique<Worker>(coordinator.server.port());
  const std::string error = error_of([&]() { Worker third(coordinator.server.port()); });
  FE_REQUIRE_MSG(error.find("max_sessions") != std::string::npos, error);
  FE_REQUIRE_EQ(first.client.epoch_state().epoch, first.hello.epoch);
  second.reset();
  wait_for([&]() { return coordinator.server.active_session_count() == 1; });
  Worker fourth(coordinator.server.port());
  FE_REQUIRE_EQ(fourth.client.epoch_state().epoch, fourth.hello.epoch);
}

FE_TEST(contract_network, a_late_greeting_still_gets_the_reason) {
  Coordinator coordinator({}, [](fe::CoordinatorServerOptions& options) { options.limits.max_sessions = 1; });
  Worker first(coordinator.server.port());
  Raw late = Raw::connect(coordinator.server.port());
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  FE_REQUIRE(late.send(frame(fe::MessageType::Hello, 1, fe::encode_hello("1.0.0", "raw"))));
  const std::optional<fe::Frame> answer = late.read_frame();
  FE_REQUIRE_MSG(answer.has_value(), "the reason did not arrive");
  FE_REQUIRE_EQ(answer->header.type, fe::MessageType::Error);
  FE_REQUIRE_EQ(first.client.epoch_state().epoch, first.hello.epoch);
}

FE_TEST(contract_network, a_trickling_peer_runs_out_of_its_budget) {
  Coordinator coordinator({}, [](fe::CoordinatorServerOptions& options) {
    options.frame_receive_budget_milliseconds = 400;
  });
  Raw peer = Raw::connect(coordinator.server.port());
  const std::vector<std::byte> hello = frame(fe::MessageType::Hello, 1, fe::encode_hello("1.0.0", "raw"));
  // One byte after the other, each well within the budget. The header alone
  // takes 20 times the budget, so the connection must end before it is through.
  bool ended = false;
  for (std::size_t index = 0; index + 1 < fe::frame_header_size && !ended; ++index) {
    ended = !peer.send({hello[index]});
    for (int pause = 0; pause < 10 && !ended; ++pause) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      ended = peer.ended();
    }
  }
  FE_REQUIRE_MSG(ended, "the budget started anew with every byte");
}

FE_TEST(contract_network, a_peer_that_does_not_read_cannot_hold_its_session) {
  Coordinator coordinator({}, [](fe::CoordinatorServerOptions& options) {
    options.frame_receive_budget_milliseconds = 200;
  });
  coordinator.populate(400);
  Raw peer = Raw::connect(coordinator.server.port(), 4096);
  (void)greet(peer);
  // Some 16 MiB of answers that nobody takes.
  std::vector<std::byte> requests;
  for (std::uint64_t index = 0; index < 400; ++index) {
    const std::vector<std::byte> request = frame(fe::MessageType::SnapshotRequest, 2 + index, empty_request());
    requests.insert(requests.end(), request.begin(), request.end());
  }
  (void)peer.send(requests);
  wait_for([&]() { return coordinator.server.active_session_count() == 0; });
  coordinator.server.stop();
}

// ---- start and stop --------------------------------------------------------

FE_TEST(contract_network, a_second_start_is_refused) {
  Coordinator coordinator;
  FE_REQUIRE_THROWS(coordinator.server.start());
  Worker worker(coordinator.server.port());
  FE_REQUIRE_EQ(worker.client.epoch_state().epoch, worker.hello.epoch);
  coordinator.server.stop();
  FE_REQUIRE_THROWS(coordinator.server.start());
}

FE_TEST(contract_network, every_stop_returns_when_all_sessions_have_ended) {
  // The session looks for a stop request once a second, so a call that does not
  // wait for it returns long before it ends.
  Coordinator coordinator({}, [](fe::CoordinatorServerOptions& options) { options.io_wait_milliseconds = 1000; });
  Worker worker(coordinator.server.port());
  std::atomic<std::size_t> left{0};
  const auto stop = [&]() {
    coordinator.server.stop();
    left.fetch_add(coordinator.server.active_session_count());
  };
  std::thread one(stop);
  std::thread two(stop);
  one.join();
  two.join();
  FE_REQUIRE_EQ(left.load(), std::size_t{0});
}

FE_TEST(contract_network, stop_releases_who_waits_for_a_shutdown_request) {
  Coordinator coordinator;
  std::thread waiter([&]() { coordinator.server.wait_for_shutdown_request(); });
  coordinator.server.stop();
  waiter.join();
  FE_REQUIRE(!coordinator.server.shutdown_requested());
}

// ---- client ----------------------------------------------------------------

FE_TEST(contract_network, an_answer_to_another_request_is_refused) {
  FakeCoordinator coordinator([](Raw& peer) {
    (void)peer.read_frame();
    fe::AuthorityValidation validation;
    validation.code = fe::AuthorityValidationCode::Current;
    validation.currentness = fe::AuthorityCurrentness::Current;
    validation.explanation = fe::Explanation(fe::ExplanationCode::AuthorityCurrent);
    peer.send(frame(fe::MessageType::ValidateResult, 2, fe::encode_validation(validation, fe::default_limits())));
    (void)peer.read_frame();
  });
  Worker worker(coordinator.port());
  worker.request = registration_request("publisher.confused", fe::WorkerBootId::generate(), worker.hello.epoch);
  std::string error;
  bool accepted = false;
  try {
    accepted = worker.client.validate_authority(worker.claim()).authorized();
  } catch (const fe::EpochError& refused) {
    error = refused.what();
  }
  const bool connected = worker.client.connected();
  worker.client.close();
  FE_REQUIRE_MSG(!accepted, "the answer to another request was taken for this one");
  FE_REQUIRE_MSG(error.find("another request") != std::string::npos, error);
  FE_REQUIRE(!connected);
}

FE_TEST(contract_network, a_client_does_not_go_on_after_a_failed_exchange) {
  Coordinator coordinator;
  coordinator.populate(60);
  fe::Limits limits = fe::default_limits();
  limits.max_frame_payload = 2048;
  limits.max_request_size = 2048;
  Worker worker(coordinator.server.port(), limits);
  // The answer is refused at its header and its payload is still under way.
  (void)error_of([&]() { (void)worker.client.snapshot(); });
  FE_REQUIRE_MSG(!worker.client.connected(), "the next call would read the rest of the last answer");
  worker.client.connect();
  FE_REQUIRE_EQ(worker.client.hello("again").epoch, worker.hello.epoch);
  FE_REQUIRE_EQ(worker.client.epoch_state().participant_count, std::size_t{60});
}

FE_TEST(contract_network, a_query_that_failed_is_not_an_unknown_participant) {
  FakeCoordinator coordinator([](Raw& peer) {
    std::uint64_t sequence = 2;
    for (const std::uint16_t code : {std::uint16_t{2}, std::uint16_t{4}}) {
      const std::optional<fe::Frame> query = peer.read_frame();
      if (!query.has_value()) {
        return;
      }
      peer.send(frame(fe::MessageType::Error, sequence++,
                      fe::encode_error(code, code == 2 ? "unknown participant" : "store failure",
                                       fe::default_limits()),
                      fe::MutationAttemptId::from_bytes(query->header.request_id)));
    }
  });
  Worker worker(coordinator.port());
  FE_REQUIRE(!worker.client.query_participant(participant("publisher.any")).has_value());
  const std::string error =
      error_of([&]() { (void)worker.client.query_participant(participant("publisher.any")); });
  FE_REQUIRE_MSG(error.find("store failure") != std::string::npos, error);
}

FE_TEST(contract_network, close_releases_a_call_that_waits_for_the_coordinator) {
  std::atomic<bool> request_received{false};
  FakeCoordinator coordinator([&](Raw& peer) {
    (void)peer.read_frame();
    request_received.store(true);
    // Never answers; returns when the client has closed the connection.
    (void)peer.read_frame();
  });
  Worker worker(coordinator.port());
  std::string error;
  std::thread caller([&]() {
    try {
      (void)worker.client.epoch_state();
    } catch (const fe::EpochError& released) {
      error = released.what();
    }
  });
  wait_for([&]() { return request_received.load(); });
  worker.client.close();
  caller.join();
  FE_REQUIRE_MSG(!error.empty(), "the call returned an answer that never came");
}

FE_TEST(contract_network, close_releases_a_wait_that_has_half_a_frame) {
  std::atomic<bool> half_sent{false};
  FakeCoordinator coordinator([&](Raw& peer) {
    std::vector<std::byte> half = frame(fe::MessageType::EpochStateResponse, 2, empty_request());
    half.resize(fe::frame_header_size / 2);
    peer.send(half);
    half_sent.store(true);
    (void)peer.read_frame();
  });
  Worker worker(coordinator.port());
  wait_for([&]() { return half_sent.load(); });
  std::thread waiter([&]() { worker.client.wait_for_disconnect(); });
  // Lets the waiter reach the half frame; the outcome does not depend on it.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  worker.client.close();
  waiter.join();
  FE_REQUIRE(!worker.client.connected());
}

FE_TEST(contract_network, a_refused_connection_is_reported_without_waiting_out_the_budget) {
  // The port is taken but nobody listens on it.
  Raw silent = Raw::create();
  fe::ClientOptions options;
  options.port = silent.bind();
  options.connect_timeout_milliseconds = 3600u * 1000u;
  fe::CoordinatorClient client(options);
  (void)error_of([&]() { client.connect(); });
  FE_REQUIRE(!client.connected());
}

// ---- programs --------------------------------------------------------------

#if defined(FE_HAVE_PROGRAMS)

namespace {

/// First line a program prints. A program that accepts what it should refuse
/// prints its regular line and is ended with this object.
struct Program {
  ChildProcess process;
  std::string line;

  Program(const std::string& executable, const std::vector<std::string>& arguments)
      : process(ChildProcessOptions{executable, arguments}) {
    line = process.try_read_line(30000).value_or("");
  }

  [[nodiscard]] bool refused() {
    return line.rfind("error ", 0) == 0 && process.try_wait(30000) == std::optional<int>(2);
  }
};

}  // namespace

FE_TEST(contract_network, a_coordinator_that_cannot_listen_leaves_the_epoch_alone) {
  Coordinator running;
  RuntimeFixture other;
  { fe::EpochRuntime runtime(runtime_options(other)); }
  Program second(FABRIC_EPOCH_COORDINATOR_EXE, {"--store", other.store_path.string(), "--port",
                                                std::to_string(running.server.port())});
  FE_REQUIRE_MSG(second.refused(), second.line);
  fe::StoreOptions options;
  options.path = other.store_path;
  FE_REQUIRE_EQ(fe::EpochStore(options).load().current_epoch, fe::CoordinatorEpoch(1));
}

FE_TEST(contract_network, a_port_outside_the_range_is_refused) {
  Coordinator coordinator;
  // Reduced to 16 bits this is the port of the running coordinator.
  const std::string port = std::to_string(65536u + coordinator.server.port());
  Program cli(FABRIC_EPOCH_CLI_EXE, {"--port", port, "show-epoch"});
  FE_REQUIRE_MSG(cli.refused(), cli.line);
  Program worker(FABRIC_EPOCH_WORKER_EXE,
                 {"--port", port, "--participant", "publisher.port", "--scope", "FABRIC:fabric-main"});
  FE_REQUIRE_MSG(worker.refused(), worker.line);
}

FE_TEST(contract_network, arguments_a_program_would_ignore_are_refused) {
  Coordinator coordinator;
  const std::string port = std::to_string(coordinator.server.port());
  RuntimeFixture storage;
  const std::string store = storage.store_path.string();

  Program misspelt(FABRIC_EPOCH_COORDINATOR_EXE,
                   {"--store", store, "--port", "0", "--replacment-policy", "REPLACE_INCUMBENT"});
  FE_REQUIRE_MSG(misspelt.refused(), misspelt.line);
  Program flag(FABRIC_EPOCH_COORDINATOR_EXE,
               {"--store", store, "--port", "0", "--allow-multi-incarnation", "false"});
  FE_REQUIRE_MSG(flag.refused(), flag.line);
  FE_REQUIRE(!std::filesystem::exists(storage.store_path));

  Program worker(FABRIC_EPOCH_WORKER_EXE, {"--port", port, "--participant", "publisher.scopes", "--scope",
                                           "FABRIC:fabric-main", "SITE:site-a"});
  FE_REQUIRE_MSG(worker.refused(), worker.line);
  FE_REQUIRE(!coordinator.runtime.query_participant(participant("publisher.scopes")).has_value());

  Program help(FABRIC_EPOCH_CLI_EXE, {"--port", port, "shutdown", "--help"});
  FE_REQUIRE_MSG(help.line.rfind("usage:", 0) == 0, help.line);
  FE_REQUIRE_EQ(help.process.try_wait(30000), std::optional<int>(0));
  FE_REQUIRE(!coordinator.server.shutdown_requested());
}

FE_TEST(contract_network, a_provenance_the_store_cannot_read_back_is_refused) {
  RuntimeFixture storage;
  Program coordinator(FABRIC_EPOCH_COORDINATOR_EXE, {"--store", storage.store_path.string(), "--port", "0",
                                                     "--provenance", std::string(5000, 'p')});
  FE_REQUIRE_MSG(coordinator.refused(), coordinator.line);
  FE_REQUIRE(!std::filesystem::exists(storage.store_path));
}

#if defined(_WIN32) || defined(__linux__)
FE_TEST(contract_network, the_cli_reports_output_that_was_not_written) {
#if defined(_WIN32)
  // Standard output is a handle that cannot be written to.
  SECURITY_ATTRIBUTES inherit{};
  inherit.nLength = sizeof(inherit);
  inherit.bInheritHandle = TRUE;
  const HANDLE sink = ::CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                    OPEN_EXISTING, 0, nullptr);
  FE_REQUIRE(sink != INVALID_HANDLE_VALUE);
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = sink;
  startup.hStdError = sink;
  startup.hStdInput = sink;
  std::string command = std::string("\"") + FABRIC_EPOCH_CLI_EXE + "\" version";
  PROCESS_INFORMATION information{};
  const BOOL created = ::CreateProcessA(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                        nullptr, nullptr, &startup, &information);
  ::CloseHandle(sink);
  FE_REQUIRE(created != 0);
  ::WaitForSingleObject(information.hProcess, INFINITE);
  DWORD code = 0;
  ::GetExitCodeProcess(information.hProcess, &code);
  ::CloseHandle(information.hThread);
  ::CloseHandle(information.hProcess);
  FE_REQUIRE_EQ(code, DWORD{2});
#else
  const int status = std::system((std::string("\"") + FABRIC_EPOCH_CLI_EXE + "\" version > /dev/full").c_str());
  FE_REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 2);
#endif
}
#endif

#endif  // FE_HAVE_PROGRAMS
