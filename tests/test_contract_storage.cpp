// Fabric Epoch 1.0.0 - Summon Software Labs
// Storage contract: whatever the runtime saves can be loaded again, a store
// that cannot be read is never taken for a missing one, and a failed or a
// superseded save leaves the authoritative image as it was.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "codec.hpp"
#include "fabric_epoch/detail/sha256.hpp"
#include "test_support.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace fe = fabric_epoch;
using namespace fe_test;

namespace {

fe::EpochStore open_store(const std::filesystem::path& path) {
  fe::StoreOptions options;
  options.path = path;
  return fe::EpochStore(options);
}

fe::DurableState state_at(std::uint64_t epoch) {
  fe::DurableState state;
  state.current_epoch = fe::CoordinatorEpoch(epoch);
  state.coordinator_boot = fe::CoordinatorBootId::generate();
  state.generation = fe::EpochGeneration(epoch);
  return state;
}

std::vector<char> bytes_of(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  FE_REQUIRE(in.good());
  return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// A state that uses every kind of record once and is accepted as it stands.
fe::DurableState full_state() {
  fe::DurableState state = state_at(5);
  state.registration_floor = fe::RegistrationGeneration(2);
  state.fence_floor = fe::FencingGeneration(1);

  fe::DurableParticipant record;
  record.id = participant("publisher.full");
  record.registration_generation = fe::RegistrationGeneration(2);
  record.fence_generation = fe::FencingGeneration(1);
  record.incarnation_floor = fe::IncarnationSequence(1);
  record.next_incarnation = fe::IncarnationSequence(4);
  record.has_active_boot = true;
  record.active_boot = fe::WorkerBootId::generate();
  record.active_incarnation = fe::IncarnationSequence(2);
  record.scopes = default_scopes();
  record.fenced_boots.push_back(fe::WorkerBootId::generate());
  fe::IdempotencyRecord attempt;
  attempt.attempt = fe::MutationAttemptId::generate();
  record.idempotency.push_back(attempt);

  fe::FenceRecord fence;
  fence.boot = record.fenced_boots.front();
  fence.participant = record.id;
  fence.generation = fe::FencingGeneration(1);
  fence.epoch = state.current_epoch;
  fence.incarnation = fe::IncarnationSequence(1);
  state.recent_fences.push_back(fence);

  fe::AuthorityGrant grant;
  grant.id = fe::AuthorityGrantId::generate();
  grant.epoch = state.current_epoch;
  grant.participant = record.id;
  grant.boot = record.active_boot;
  grant.incarnation = record.active_incarnation;
  grant.scopes = default_scopes();
  grant.generation = fe::GrantGeneration(1);
  state.grants.push_back(grant);

  fe::EpochTransitionRecord transition;
  transition.id = fe::EpochTransitionId::generate();
  transition.from_epoch = fe::CoordinatorEpoch(4);
  transition.to_epoch = fe::CoordinatorEpoch(5);
  transition.coordinator_boot = state.coordinator_boot;
  transition.generation = fe::EpochGeneration(1);
  state.transitions.push_back(transition);

  state.participants.push_back(record);
  return state;
}

/// Builds the documented image around a payload without the library's own
/// validation, as a damaged or foreign writer would.
std::vector<std::byte> image_of(const fe::DurableState& state) {
  const std::vector<std::byte> payload = fe::detail::encode_durable_payload(state);
  fe::detail::ByteWriter writer;
  writer.u32(0x46424550u);
  writer.u32(1);
  writer.u32(static_cast<std::uint32_t>(payload.size()));
  writer.raw(payload);
  const auto digest = fe::detail::Sha256::hash(writer.span());
  writer.fixed32(digest);
  return writer.take();
}

fe::FenceWorkerRequest fence_of(const std::string& name, const fe::WorkerBootId& boot, fe::CoordinatorEpoch epoch) {
  fe::FenceWorkerRequest request;
  request.attempt = fe::MutationAttemptId::generate();
  request.expected_epoch = epoch;
  request.participant = participant(name);
  request.boot = boot;
  return request;
}

/// Makes an existing file impossible to examine and gives it back untouched.
class Unreachable {
 public:
  explicit Unreachable(const std::filesystem::path& path) : path_(path) {
#if defined(_WIN32)
    // A pending deletion refuses every open until it is taken back.
    handle_ = ::CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    FE_REQUIRE(handle_ != INVALID_HANDLE_VALUE);
    FE_REQUIRE(mark(TRUE));
#else
    // A symbolic link to itself can never be followed.
    aside_ = path;
    aside_ += ".aside";
    std::filesystem::rename(path, aside_);
    std::filesystem::create_symlink(path, path_);
#endif
  }
  ~Unreachable() {
#if defined(_WIN32)
    if (handle_ != INVALID_HANDLE_VALUE) {
      (void)mark(FALSE);
      ::CloseHandle(handle_);
    }
#else
    std::error_code error;
    std::filesystem::remove(path_, error);
    std::filesystem::rename(aside_, path_, error);
#endif
  }
  Unreachable(const Unreachable&) = delete;
  Unreachable& operator=(const Unreachable&) = delete;

 private:
  std::filesystem::path path_;
#if defined(_WIN32)
  [[nodiscard]] bool mark(BOOL pending) {
    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = static_cast<BOOLEAN>(pending);
    return ::SetFileInformationByHandle(handle_, FileDispositionInfo, &disposition, sizeof(disposition)) != 0;
  }
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  std::filesystem::path aside_;
#endif
};

}  // namespace

FE_TEST(contract_storage, a_history_without_provenance_loads_again) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options;
  options.store_path = fixture.store_path;
  for (std::uint64_t epoch = 1; epoch <= 6; ++epoch) {
    fe::EpochRuntime runtime(options);
    FE_REQUIRE_EQ(runtime.current_epoch().value(), epoch);
    FE_REQUIRE_EQ(runtime.transition_history(16).size(), static_cast<std::size_t>(epoch));
  }
}

FE_TEST(contract_storage, a_fence_note_never_makes_the_store_unloadable) {
  RuntimeFixture fixture;
  for (const std::string& note : {std::string("line one\nline two"), std::string(5000, 'n'), std::string("\xC3\xA9")}) {
    {
      fe::EpochRuntime runtime(runtime_options(fixture));
      const fe::WorkerBootId boot = fe::WorkerBootId::generate();
      FE_REQUIRE_EQ(runtime.register_participant(registration_request("publisher.note", boot, runtime.current_epoch())).outcome,
                    fe::RegistrationOutcome::Registered);
      fe::FenceWorkerRequest fence = fence_of("publisher.note", boot, runtime.current_epoch());
      fence.note = fe::BoundedText::from_validated(note);
      try {
        (void)runtime.fence_worker(fence);
      } catch (const fe::EpochError&) {
        // Refusing the request is fine, saving an image nobody can load is not.
      }
      FE_REQUIRE_NO_THROW(open_store(fixture.store_path).load());
    }
    fe::EpochRuntime reopened(runtime_options(fixture));
    FE_REQUIRE(reopened.query_participant(participant("publisher.note")).has_value());
  }
}

FE_TEST(contract_storage, scopes_and_texts_within_the_configured_limits_load_again) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_scopes_per_grant = 100;
  options.limits.max_string_size = 8192;
  fe::ScopeSet wide;
  for (int index = 0; index < 80; ++index) {
    FE_REQUIRE(wide.insert(scope(fe::ScopeKind::Entity, "node" + std::to_string(index)), 100));
  }
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const std::string note(6000, 'n');
  {
    fe::EpochRuntime runtime(options);
    const fe::RegistrationResult registered =
        runtime.register_participant(registration_request("publisher.wide", boot, runtime.current_epoch(), wide));
    FE_REQUIRE_EQ(registered.outcome, fe::RegistrationOutcome::Registered);
    FE_REQUIRE_EQ(open_store(fixture.store_path).load().participants.front().scopes.size(), std::size_t{80});
    fe::GrantAuthorityRequest grant;
    grant.attempt = fe::MutationAttemptId::generate();
    grant.expected_epoch = runtime.current_epoch();
    grant.participant = participant("publisher.wide");
    grant.boot = boot;
    grant.incarnation = *registered.incarnation;
    grant.scopes = wide;
    FE_REQUIRE_EQ(runtime.grant_authority(grant).outcome, fe::GrantOutcome::Granted);
    fe::FenceWorkerRequest fence = fence_of("publisher.wide", boot, runtime.current_epoch());
    fence.note = fe::BoundedText::from_validated(note);
    FE_REQUIRE_EQ(runtime.fence_worker(fence).outcome, fe::FenceOutcome::Fenced);
  }
  fe::EpochRuntime reopened(options);
  FE_REQUIRE_EQ(reopened.query_participant(participant("publisher.wide"))->scopes.size(), std::size_t{80});
  const std::vector<fe::FenceRecord> fences = reopened.list_fences();
  FE_REQUIRE_EQ(fences.size(), std::size_t{1});
  FE_REQUIRE_EQ(fences.front().note.value(), note);
}

FE_TEST(contract_storage, a_value_the_decoder_refuses_is_never_encoded) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  const fe::DurableState valid = full_state();
  FE_REQUIRE_NO_THROW(store.decode(store.encode(valid)));

  const std::vector<std::pair<std::string, std::function<void(fe::DurableState&)>>> cases = {
      {"participant identifier",
       [](fe::DurableState& state) {
         state.participants.front().id = fe::ParticipantId::from_validated("publisher with spaces");
       }},
      {"participant identifier length",
       [](fe::DurableState& state) {
         state.participants.front().id = fe::ParticipantId::from_validated(std::string(129, 'p'));
       }},
      {"incarnation policy",
       [](fe::DurableState& state) {
         state.participants.front().policy = static_cast<fe::IncarnationPolicy>(7);
       }},
      {"empty scope subject",
       [](fe::DurableState& state) {
         (void)state.participants.front().scopes.insert(fe::AuthorityScope{}, 32);
       }},
      {"scope kind",
       [](fe::DurableState& state) {
         (void)state.participants.front().scopes.insert(
             *fe::AuthorityScope::parse(static_cast<fe::ScopeKind>(9), "subject"), 32);
       }},
      {"grant scope subject",
       [](fe::DurableState& state) { (void)state.grants.front().scopes.insert(fe::AuthorityScope{}, 32); }},
      {"grant participant",
       [](fe::DurableState& state) { state.grants.front().participant = fe::ParticipantId{}; }},
      {"grant provenance",
       [](fe::DurableState& state) {
         state.grants.front().provenance = fe::BoundedText::from_validated("bell\x07");
       }},
      {"fence participant",
       [](fe::DurableState& state) {
         state.recent_fences.front().participant = fe::ParticipantId::from_validated("-leading");
       }},
      {"fence reason",
       [](fe::DurableState& state) { state.recent_fences.front().reason = static_cast<fe::FenceReason>(8); }},
      {"fence note",
       [](fe::DurableState& state) {
         state.recent_fences.front().note = fe::BoundedText::from_validated("two\nlines");
       }},
      {"transition cause",
       [](fe::DurableState& state) {
         state.transitions.front().cause = static_cast<fe::EpochTransitionCause>(4);
       }},
      {"transition provenance",
       [](fe::DurableState& state) {
         state.transitions.front().provenance = fe::BoundedText::from_validated("two\nlines");
       }},
      {"operation",
       [](fe::DurableState& state) {
         state.participants.front().idempotency.front().operation = static_cast<fe::OperationKind>(7);
       }},
  };
  std::string accepted;
  for (const auto& entry : cases) {
    fe::DurableState state = valid;
    entry.second(state);
    bool refused = false;
    try {
      (void)store.encode(state);
    } catch (const fe::EpochError&) {
      refused = true;
    }
    if (!refused) {
      accepted += entry.first + "; ";
    }
  }
  FE_REQUIRE_MSG(accepted.empty(), "encoded although no load accepts it: " + accepted);
}

FE_TEST(contract_storage, contradictory_incarnations_are_rejected) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  FE_REQUIRE_NO_THROW(store.decode(image_of(full_state())));

  fe::DurableState fenced = full_state();
  fenced.recent_fences.front().boot = fenced.participants.front().active_boot;
  FE_REQUIRE_THROWS(store.decode(image_of(fenced)));

  fe::DurableState unissued = full_state();
  unissued.participants.front().active_incarnation = fe::IncarnationSequence(0);
  FE_REQUIRE_THROWS(store.decode(image_of(unissued)));

  fe::DurableState doubled = full_state();
  fe::ActiveIncarnation second;
  second.boot = fe::WorkerBootId::generate();
  second.sequence = fe::IncarnationSequence(3);
  second.registered_at_generation = fe::RegistrationGeneration(2);
  doubled.participants.front().extra_incarnations.push_back(second);
  FE_REQUIRE_THROWS(store.decode(image_of(doubled)));
  doubled.participants.front().policy = fe::IncarnationPolicy::MultiIncarnation;
  FE_REQUIRE_NO_THROW(store.decode(image_of(doubled)));
}

FE_TEST(contract_storage, an_unexaminable_image_is_not_a_missing_one) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  store.save(state_at(7));
  std::filesystem::remove(store.watermark_path());
  {
    const Unreachable blocked(fixture.store_path);
    FE_REQUIRE_THROWS(store.load());
  }
  FE_REQUIRE_EQ(store.load().current_epoch.value(), std::uint64_t{7});
}

FE_TEST(contract_storage, an_unexaminable_watermark_does_not_hide_a_rollback) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  store.save(state_at(4));
  const std::vector<char> older = bytes_of(fixture.store_path);
  store.save(state_at(9));
  {
    std::ofstream out(fixture.store_path, std::ios::binary | std::ios::trunc);
    out.write(older.data(), static_cast<std::streamsize>(older.size()));
    FE_REQUIRE(out.good());
  }
  {
    const Unreachable blocked(store.watermark_path());
    FE_REQUIRE_THROWS(store.load());
  }
  FE_REQUIRE_THROWS(store.load());
}

FE_TEST(contract_storage, a_lost_image_beside_its_watermark_is_not_a_fresh_store) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  store.save(state_at(6));
  const std::filesystem::path aside = fixture.directory.file("aside.store");
  std::filesystem::rename(fixture.store_path, aside);
  FE_REQUIRE_THROWS(store.load());
  expect_runtime_construction_fails(runtime_options(fixture));
  FE_REQUIRE(!store.exists());
  std::filesystem::rename(aside, fixture.store_path);
  fe::EpochRuntime runtime(runtime_options(fixture));
  FE_REQUIRE_EQ(runtime.current_epoch().value(), std::uint64_t{7});
}

FE_TEST(contract_storage, a_superseded_coordinator_cannot_roll_the_store_back) {
  RuntimeFixture fixture;
  fe::EpochRuntime superseded(runtime_options(fixture));
  const fe::CoordinatorEpoch old_epoch = superseded.current_epoch();
  fe::EpochRuntime successor(runtime_options(fixture));
  FE_REQUIRE(successor.current_epoch() > old_epoch);

  FE_REQUIRE_THROWS(superseded.register_participant(
      registration_request("publisher.late", fe::WorkerBootId::generate(), old_epoch)));
  FE_REQUIRE(!superseded.query_participant(participant("publisher.late")).has_value());
  FE_REQUIRE_THROWS(superseded.flush());

  const fe::DurableState durable = open_store(fixture.store_path).load();
  FE_REQUIRE_EQ(durable.current_epoch, successor.current_epoch());
  FE_REQUIRE_EQ(durable.coordinator_boot, successor.coordinator_boot());
}

FE_TEST(contract_storage, saves_from_many_threads_leave_a_loadable_store) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  constexpr std::uint64_t kThreads = 8;
  constexpr std::uint64_t kRounds = 24;
  std::atomic<std::uint64_t> next{0};
  std::atomic<int> failed{0};
  std::vector<std::thread> threads;
  for (std::uint64_t index = 0; index < kThreads; ++index) {
    threads.emplace_back([&]() {
      for (std::uint64_t round = 0; round < kRounds; ++round) {
        try {
          store.save(state_at(next.fetch_add(1) + 1));
        } catch (const fe::EpochError& error) {
          // An epoch that was overtaken by a higher one is refused as such.
          if (error.category() != fe::ErrorCategory::CorruptState) {
            failed.fetch_add(1);
          }
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  FE_REQUIRE_EQ(failed.load(), 0);
  FE_REQUIRE_EQ(store.load().current_epoch.value(), kThreads * kRounds);
  FE_REQUIRE_EQ(store.highest_persisted_epoch().value(), kThreads * kRounds);
}

FE_TEST(contract_storage, a_reader_never_fails_a_save_and_never_sees_a_false_rollback) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  store.save(state_at(1));
  std::atomic<bool> stop{false};
  std::atomic<int> reads{0};
  std::string reader_error;
  std::thread reader([&]() {
    while (!stop.load()) {
      try {
        (void)store.load();
        reads.fetch_add(1);
      } catch (const std::exception& error) {
        reader_error = error.what();
        reads.fetch_add(1);
        return;
      }
    }
  });
  while (reads.load() == 0) {
    std::this_thread::yield();
  }
  std::string writer_error;
  try {
    for (std::uint64_t epoch = 2; epoch <= 400; ++epoch) {
      store.save(state_at(epoch));
    }
  } catch (const std::exception& error) {
    writer_error = error.what();
  }
  stop.store(true);
  reader.join();
  FE_REQUIRE_MSG(writer_error.empty(), "a save failed while the store was read: " + writer_error);
  FE_REQUIRE_MSG(reader_error.empty(), "a read failed while the store was saved: " + reader_error);
}

FE_TEST(contract_storage, an_oversized_file_is_refused_with_a_structured_error) {
  RuntimeFixture fixture;
  constexpr std::uint64_t kDeclaredSize = std::uint64_t{1} << 42;
  { const std::ofstream create(fixture.store_path, std::ios::binary); }
#if defined(_WIN32)
  // Sparse, so the declared size takes no space on the disk.
  const HANDLE handle = ::CreateFileW(fixture.store_path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
  FE_REQUIRE(handle != INVALID_HANDLE_VALUE);
  DWORD returned = 0;
  LARGE_INTEGER end{};
  end.QuadPart = static_cast<LONGLONG>(kDeclaredSize);
  const bool sized = ::DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) != 0 &&
                     ::SetFilePointerEx(handle, end, nullptr, FILE_BEGIN) != 0 && ::SetEndOfFile(handle) != 0;
  ::CloseHandle(handle);
  FE_REQUIRE(sized);
#else
  std::filesystem::resize_file(fixture.store_path, kDeclaredSize);
#endif
  bool structured = false;
  try {
    (void)open_store(fixture.store_path).load();
  } catch (const fe::EpochError& error) {
    structured = error.category() == fe::ErrorCategory::ResourceLimit;
  } catch (const std::exception&) {
    structured = false;
  }
  FE_REQUIRE(structured);
}

#if defined(_WIN32)

FE_TEST(contract_storage, a_failed_watermark_leaves_the_previous_epoch_authoritative) {
  RuntimeFixture fixture;
  const fe::EpochStore store = open_store(fixture.store_path);
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::CoordinatorEpoch before = runtime.current_epoch();
  fe::EpochAdvanceRequest advance;
  advance.attempt = fe::MutationAttemptId::generate();
  advance.expected_epoch = before;

  // Readable for everyone, replaceable for nobody.
  const HANDLE held = ::CreateFileW(store.watermark_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  FE_REQUIRE(held != INVALID_HANDLE_VALUE);
  bool refused = false;
  try {
    (void)runtime.advance_epoch(advance);
  } catch (const fe::EpochError&) {
    refused = true;
  }
  const std::uint64_t durable = store.load().current_epoch.value();
  ::CloseHandle(held);
  FE_REQUIRE(refused);
  FE_REQUIRE_EQ(runtime.current_epoch(), before);
  FE_REQUIRE_EQ(durable, before.value());

  advance.attempt = fe::MutationAttemptId::generate();
  FE_REQUIRE_EQ(runtime.advance_epoch(advance).outcome, fe::EpochAdvanceOutcome::Advanced);
  FE_REQUIRE_EQ(store.load().current_epoch.value(), before.value() + 1);
  FE_REQUIRE_EQ(store.highest_persisted_epoch().value(), before.value() + 1);
}

#endif

FE_TEST(contract_storage, an_explanation_does_not_depend_on_the_order_of_equal_keys) {
  fe::Explanation first(fe::ExplanationCode::ScopeMissing);
  first.with("scope", "SITE:b").with("scope", "SITE:a").with("reason", "missing");
  fe::Explanation second(fe::ExplanationCode::ScopeMissing);
  second.with("scope", "SITE:a").with("reason", "missing").with("scope", "SITE:b");
  FE_REQUIRE_EQ(first.render(), second.render());
  FE_REQUIRE(first == second);
}
