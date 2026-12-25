// Fabric Epoch 1.0.0 - Summon Software Labs
// The promises of the authority state, each followed to the line that keeps it:
// rollback of a failed save, retention, replay, grants, sessions and epochs.
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "fabric_epoch/fabric_epoch.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

namespace fe = fabric_epoch;
using namespace fe_test;

namespace {

/// Makes every save of the store fail while it exists: a malformed watermark is
/// refused before anything is written. The original content returns afterwards.
class BrokenStore {
 public:
  explicit BrokenStore(const RuntimeFixture& fixture) : path_(fixture.store_path) {
    path_ += ".watermark";
    std::ifstream in(path_, std::ios::binary);
    FE_REQUIRE(in.good());
    original_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    in.close();
    write("not a watermark");
  }
  ~BrokenStore() { write(original_); }
  BrokenStore(const BrokenStore&) = delete;
  BrokenStore& operator=(const BrokenStore&) = delete;

 private:
  void write(const std::string& text) const {
    std::ofstream out(path_, std::ios::binary | std::ios::trunc);
    out << text;
  }

  std::filesystem::path path_;
  std::string original_;
};

fe::RegistrationResult enlist(fe::EpochRuntime& runtime, const std::string& name, const fe::WorkerBootId& boot) {
  const fe::RegistrationResult result =
      runtime.register_participant(registration_request(name, boot, runtime.current_epoch()));
  FE_REQUIRE_MSG(result.outcome == fe::RegistrationOutcome::Registered, result.explanation.render());
  return result;
}

fe::FenceWorkerRequest fence_of(const fe::EpochRuntime& runtime, const std::string& name,
                                const fe::WorkerBootId& boot) {
  fe::FenceWorkerRequest request;
  request.attempt = fe::MutationAttemptId::generate();
  request.expected_epoch = runtime.current_epoch();
  request.participant = participant(name);
  request.boot = boot;
  return request;
}

void fence(fe::EpochRuntime& runtime, const std::string& name, const fe::WorkerBootId& boot) {
  FE_REQUIRE_EQ(runtime.fence_worker(fence_of(runtime, name, boot)).outcome, fe::FenceOutcome::Fenced);
}

/// Registers a fresh incarnation and fences it: one more entry in the history.
fe::WorkerBootId spend(fe::EpochRuntime& runtime, const std::string& name) {
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  (void)enlist(runtime, name, boot);
  fence(runtime, name, boot);
  return boot;
}

fe::GrantAuthorityRequest grant_for(const fe::EpochRuntime& runtime, const std::string& name,
                                    const fe::WorkerBootId& boot, const fe::RegistrationResult& registered,
                                    std::optional<fe::AuthorityGrantId> parent = std::nullopt) {
  fe::GrantAuthorityRequest request;
  request.attempt = fe::MutationAttemptId::generate();
  request.expected_epoch = runtime.current_epoch();
  request.participant = participant(name);
  request.boot = boot;
  request.incarnation = registered.incarnation.value_or(fe::IncarnationSequence(0));
  request.scopes = default_scopes();
  request.parent = parent;
  return request;
}

fe::AuthorityGrantId granted_id(const fe::GrantResult& result) {
  FE_REQUIRE_MSG(result.outcome == fe::GrantOutcome::Granted && result.grant.has_value(),
                 result.explanation.render());
  return result.grant.value_or(fe::AuthorityGrantId{});
}

fe::RevokeAuthorityRequest revocation_of(const fe::EpochRuntime& runtime, const fe::AuthorityGrantId& grant) {
  fe::RevokeAuthorityRequest request;
  request.attempt = fe::MutationAttemptId::generate();
  request.expected_epoch = runtime.current_epoch();
  request.grant = grant;
  return request;
}

fe::EpochAdvanceRequest advancement_of(const fe::EpochRuntime& runtime) {
  fe::EpochAdvanceRequest request;
  request.attempt = fe::MutationAttemptId::generate();
  request.expected_epoch = runtime.current_epoch();
  return request;
}

fe::EpochAdvanceResult advance(fe::EpochRuntime& runtime) {
  const fe::EpochAdvanceResult result = runtime.advance_epoch(advancement_of(runtime));
  FE_REQUIRE_EQ(result.outcome, fe::EpochAdvanceOutcome::Advanced);
  return result;
}

fe::RetireParticipantRequest retirement_of(const fe::EpochRuntime& runtime, const std::string& name) {
  fe::RetireParticipantRequest request;
  request.attempt = fe::MutationAttemptId::generate();
  request.expected_epoch = runtime.current_epoch();
  request.participant = participant(name);
  return request;
}

fe::ValidateAuthorityRequest question(const std::string& name, const fe::WorkerBootId& boot,
                                      const fe::RegistrationResult& registered,
                                      std::optional<fe::AuthorityGrantId> grant = std::nullopt) {
  fe::ValidateAuthorityRequest request;
  request.token = token_for(registered, participant(name), boot);
  request.scope = scope(fe::ScopeKind::Fabric, "fabric-main");
  request.grant = grant;
  return request;
}

fe::SessionBinding binding_of(const std::string& name, const fe::WorkerBootId& boot,
                              const fe::RegistrationResult& registered) {
  fe::SessionBinding binding;
  binding.id = fe::SessionId::generate();
  binding.participant = participant(name);
  binding.boot = boot;
  binding.incarnation = registered.incarnation.value_or(fe::IncarnationSequence(0));
  binding.epoch = registered.epoch;
  binding.registration_generation = registered.registration_generation.value_or(fe::RegistrationGeneration(0));
  return binding;
}

bool is_revoked(const fe::EpochRuntime& runtime, const fe::AuthorityGrantId& grant) {
  for (const auto& view : runtime.list_grants()) {
    if (view.id == grant) {
      return view.revoked;
    }
  }
  FE_REQUIRE_MSG(false, "the grant is not listed");
  return false;
}

/// Opens the store without advancing the epoch, as a fresh process would.
fe::EpochRuntimeOptions attached_options(const RuntimeFixture& fixture) {
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.advance_epoch_on_open = false;
  return options;
}

}  // namespace

// ---- a failed save takes everything back ----------------------------------

FE_TEST(contract_authority, a_failed_registration_removes_only_the_new_participant) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  (void)enlist(runtime, "publisher.m", fe::WorkerBootId::generate());
  (void)enlist(runtime, "publisher.z", fe::WorkerBootId::generate());
  const fe::SnapshotDigest before = runtime.snapshot().digest;
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.register_participant(
        registration_request("publisher.a", fe::WorkerBootId::generate(), runtime.current_epoch())));
    const std::vector<fe::RegisterParticipantRequest> batch = {
        registration_request("publisher.b", fe::WorkerBootId::generate(), runtime.current_epoch()),
        registration_request("publisher.n", fe::WorkerBootId::generate(), runtime.current_epoch())};
    FE_REQUIRE_THROWS(runtime.register_participants(batch));
  }
  FE_REQUIRE(!runtime.query_participant(participant("publisher.a")).has_value());
  FE_REQUIRE(runtime.query_participant(participant("publisher.z")).has_value());
  FE_REQUIRE_EQ(runtime.list_participants().size(), std::size_t{2});
  FE_REQUIRE_EQ(runtime.snapshot().digest, before);
  FE_REQUIRE(runtime.check_indexes());
}

FE_TEST(contract_authority, a_failed_fence_is_not_answered_as_done_on_retry) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.fence", boot);
  const fe::FenceWorkerRequest request = fence_of(runtime, "publisher.fence", boot);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.fence_worker(request));
  }
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.fence", boot, registered)).code,
                fe::AuthorityValidationCode::Current);
  FE_REQUIRE_EQ(runtime.fence_worker(request).outcome, fe::FenceOutcome::Fenced);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.fence", boot, registered)).code,
                fe::AuthorityValidationCode::StaleWorkerBoot);
}

FE_TEST(contract_authority, a_failed_grant_is_not_answered_as_done_on_retry) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.grant", boot);
  const fe::GrantAuthorityRequest request = grant_for(runtime, "publisher.grant", boot, registered);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.grant_authority(request));
  }
  FE_REQUIRE(runtime.list_grants().empty());
  const fe::AuthorityGrantId grant = granted_id(runtime.grant_authority(request));
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.grant", boot, registered, grant)).code,
                fe::AuthorityValidationCode::Current);
}

FE_TEST(contract_authority, a_failed_retirement_is_not_answered_as_done_on_retry) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  (void)enlist(runtime, "publisher.retire", fe::WorkerBootId::generate());
  const fe::RetireParticipantRequest request = retirement_of(runtime, "publisher.retire");
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.retire_participant(request));
  }
  const auto kept = runtime.query_participant(request.participant);
  FE_REQUIRE(kept.has_value() && !kept->retired && kept->has_active_incarnation);
  FE_REQUIRE_EQ(runtime.retire_participant(request).outcome, fe::RetireOutcome::Retired);
  const auto retired = runtime.query_participant(request.participant);
  FE_REQUIRE(retired.has_value() && retired->retired);
}

FE_TEST(contract_authority, a_failed_epoch_advance_is_not_answered_as_done_on_retry) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::CoordinatorEpoch before = runtime.current_epoch();
  const fe::EpochAdvanceRequest request = advancement_of(runtime);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.advance_epoch(request));
  }
  FE_REQUIRE_EQ(runtime.current_epoch(), before);
  const fe::EpochAdvanceResult retried = runtime.advance_epoch(request);
  FE_REQUIRE_EQ(retried.outcome, fe::EpochAdvanceOutcome::Advanced);
  FE_REQUIRE(!retried.replayed);
  FE_REQUIRE_EQ(runtime.current_epoch().value(), before.value() + 1);
}

FE_TEST(contract_authority, a_failed_epoch_advance_with_a_full_history_leaves_the_store_usable) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_transition_history = 2;
  fe::EpochRuntime runtime(options);
  (void)advance(runtime);
  const std::vector<fe::EpochTransitionRecord> history = runtime.transition_history(8);
  FE_REQUIRE_EQ(history.size(), std::size_t{2});
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.advance_epoch(advancement_of(runtime)));
  }
  const std::vector<fe::EpochTransitionRecord> kept = runtime.transition_history(8);
  FE_REQUIRE_EQ(kept.size(), std::size_t{2});
  FE_REQUIRE_EQ(kept.front().id, history.front().id);
  FE_REQUIRE_EQ(kept.back().id, history.back().id);
  FE_REQUIRE_NO_THROW(enlist(runtime, "publisher.after", fe::WorkerBootId::generate()));
}

FE_TEST(contract_authority, a_failed_fence_with_a_full_history_keeps_the_worker_and_the_oldest_record) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_recent_fences = 2;
  fe::EpochRuntime runtime(options);
  const fe::WorkerBootId oldest = spend(runtime, "publisher.one");
  (void)spend(runtime, "publisher.two");
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.three", boot);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.fence_worker(fence_of(runtime, "publisher.three", boot)));
  }
  const std::vector<fe::FenceRecord> kept = runtime.list_fences();
  FE_REQUIRE_EQ(kept.size(), std::size_t{2});
  FE_REQUIRE_EQ(kept.front().boot, oldest);
  FE_REQUIRE(!runtime.query_fence(participant("publisher.three"), boot).fenced);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.three", boot, registered)).code,
                fe::AuthorityValidationCode::Current);
  FE_REQUIRE_NO_THROW(enlist(runtime, "publisher.four", fe::WorkerBootId::generate()));
  FE_REQUIRE(runtime.check_indexes());
}

FE_TEST(contract_authority, a_failed_revocation_does_not_revive_a_derived_grant_revoked_before) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.tree", boot);
  const fe::AuthorityGrantId parent =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.tree", boot, registered)));
  const fe::AuthorityGrantId child =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.tree", boot, registered, parent)));
  FE_REQUIRE_EQ(runtime.revoke_authority(revocation_of(runtime, child)).outcome, fe::RevokeOutcome::Revoked);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.revoke_authority(revocation_of(runtime, parent)));
  }
  FE_REQUIRE(!is_revoked(runtime, parent));
  FE_REQUIRE(is_revoked(runtime, child));
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.tree", boot, registered, child)).code,
                fe::AuthorityValidationCode::Revoked);
}

FE_TEST(contract_authority, a_failed_revocation_with_a_full_attempt_table_is_not_remembered) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_idempotency_records_per_participant = 1;
  fe::EpochRuntime runtime(options);
  const fe::EpochAdvanceRequest filler = advancement_of(runtime);
  FE_REQUIRE_EQ(runtime.advance_epoch(filler).outcome, fe::EpochAdvanceOutcome::Advanced);
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.table", boot);
  const fe::AuthorityGrantId grant =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.table", boot, registered)));
  const fe::RevokeAuthorityRequest request = revocation_of(runtime, grant);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.revoke_authority(request));
  }
  FE_REQUIRE(runtime.advance_epoch(filler).replayed);
  FE_REQUIRE_EQ(runtime.revoke_authority(request).outcome, fe::RevokeOutcome::Revoked);
  FE_REQUIRE(is_revoked(runtime, grant));
}

FE_TEST(contract_authority, a_session_whose_closing_fence_failed_can_be_closed_again) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.lost", boot);
  const fe::SessionBinding binding = binding_of("publisher.lost", boot, registered);
  FE_REQUIRE(runtime.bind_session(binding));
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.close_session(binding.id, fe::SessionClosureReason::PeerDisconnect));
  }
  FE_REQUIRE_EQ(runtime.session_count(), std::size_t{1});
  FE_REQUIRE_EQ(runtime.close_session(binding.id, fe::SessionClosureReason::PeerDisconnect).outcome,
                fe::FenceOutcome::Fenced);
  FE_REQUIRE_EQ(runtime.session_count(), std::size_t{0});
}

FE_TEST(contract_authority, an_exhausted_counter_leaves_no_trace_in_the_indexes) {
  RuntimeFixture fixture;
  {
    fe::StoreOptions store_options;
    store_options.path = fixture.store_path;
    const fe::EpochStore store(store_options);
    fe::DurableState state;
    state.current_epoch = fe::CoordinatorEpoch(4);
    state.coordinator_boot = fe::CoordinatorBootId::generate();
    state.generation = fe::EpochGeneration(fe::EpochGeneration::max_value);
    store.save(state);
  }
  fe::EpochRuntime runtime(attached_options(fixture));
  FE_REQUIRE_THROWS(runtime.register_participant(
      registration_request("publisher.full", fe::WorkerBootId::generate(), runtime.current_epoch())));
  FE_REQUIRE(runtime.list_participants().empty());
  FE_REQUIRE_EQ(runtime.state().active_worker_count, std::size_t{0});
  FE_REQUIRE(runtime.check_indexes());
}

// ---- superseded coordinators ----------------------------------------------

FE_TEST(contract_authority, a_superseded_coordinator_cannot_replace_the_newer_image) {
  RuntimeFixture fixture;
  fe::EpochRuntime old_coordinator(runtime_options(fixture));
  fe::EpochRuntime new_coordinator(runtime_options(fixture));
  (void)enlist(new_coordinator, "publisher.kept", fe::WorkerBootId::generate());
  FE_REQUIRE_THROWS(old_coordinator.register_participant(registration_request(
      "publisher.late", fe::WorkerBootId::generate(), old_coordinator.current_epoch())));
  FE_REQUIRE_THROWS(old_coordinator.flush());
  fe::EpochRuntime next(runtime_options(fixture));
  FE_REQUIRE(next.current_epoch() > new_coordinator.current_epoch());
  FE_REQUIRE(next.query_participant(participant("publisher.kept")).has_value());
}

FE_TEST(contract_authority, a_superseded_coordinator_cannot_issue_an_epoch_a_second_time) {
  RuntimeFixture fixture;
  fe::EpochRuntime old_coordinator(runtime_options(fixture));
  const fe::EpochRuntime new_coordinator(runtime_options(fixture));
  const fe::CoordinatorEpoch before = old_coordinator.current_epoch();
  FE_REQUIRE_THROWS(old_coordinator.advance_epoch(advancement_of(old_coordinator)));
  FE_REQUIRE_EQ(old_coordinator.current_epoch(), before);
}

FE_TEST(contract_authority, a_lost_image_does_not_restart_the_epoch_sequence) {
  RuntimeFixture fixture;
  {
    fe::EpochRuntime runtime(runtime_options(fixture));
    (void)advance(runtime);
  }
  // The watermark still knows that epoch 2 was authoritative.
  FE_REQUIRE(std::filesystem::remove(fixture.store_path));
  expect_runtime_construction_fails(runtime_options(fixture));
  FE_REQUIRE(!std::filesystem::exists(fixture.store_path));
}

// ---- epochs ---------------------------------------------------------------

FE_TEST(contract_authority, an_advance_names_the_process_that_established_the_epoch) {
  RuntimeFixture fixture;
  { const fe::EpochRuntime first(runtime_options(fixture)); }
  fe::EpochRuntimeOptions options = attached_options(fixture);
  options.coordinator_boot = fe::CoordinatorBootId::generate();
  fe::EpochRuntime attached(options);
  const fe::EpochAdvanceResult advanced = advance(attached);
  FE_REQUIRE_EQ(advanced.coordinator_boot, *options.coordinator_boot);
  const std::vector<fe::EpochTransitionRecord> history = attached.transition_history(1);
  FE_REQUIRE_EQ(history.size(), std::size_t{1});
  FE_REQUIRE_EQ(history.back().coordinator_boot, *options.coordinator_boot);
}

FE_TEST(contract_authority, an_advance_records_the_provenance_of_its_request) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  fe::EpochAdvanceRequest request = advancement_of(runtime);
  request.provenance = fe::BoundedText::from_validated("operator ticket 4711");
  FE_REQUIRE_EQ(runtime.advance_epoch(request).outcome, fe::EpochAdvanceOutcome::Advanced);
  const std::vector<fe::EpochTransitionRecord> history = runtime.transition_history(1);
  FE_REQUIRE_EQ(history.size(), std::size_t{1});
  FE_REQUIRE_EQ(history.back().provenance.value(), std::string("operator ticket 4711"));
}

FE_TEST(contract_authority, a_replayed_advance_returns_its_own_transition_after_later_ones) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::EpochAdvanceRequest request = advancement_of(runtime);
  const fe::EpochAdvanceResult first = runtime.advance_epoch(request);
  FE_REQUIRE(first.transition.has_value());
  (void)advance(runtime);
  const fe::EpochAdvanceResult replay = runtime.advance_epoch(request);
  FE_REQUIRE(replay.replayed);
  FE_REQUIRE_EQ(replay.epoch, first.epoch);
  FE_REQUIRE_EQ(replay.transition, first.transition);
}

// ---- registration ---------------------------------------------------------

FE_TEST(contract_authority, a_registration_retried_after_an_epoch_advance_is_not_reported_as_live) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  fe::RegisterParticipantRequest request =
      registration_request("publisher.retry", boot, runtime.current_epoch());
  FE_REQUIRE_EQ(runtime.register_participant(request).outcome, fe::RegistrationOutcome::Registered);
  (void)advance(runtime);
  request.expected_epoch = runtime.current_epoch();
  const fe::RegistrationResult retried = runtime.register_participant(request);
  FE_REQUIRE_EQ(retried.outcome, fe::RegistrationOutcome::RevalidationRequired);
  FE_REQUIRE(!retried.incarnation.has_value());
  FE_REQUIRE_EQ(runtime.state().active_worker_count, std::size_t{0});
}

FE_TEST(contract_authority, the_stale_epoch_and_the_retirement_are_reported_before_policy_and_limits) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_scopes_per_grant = 1;
  options.registrable_scope_kinds[static_cast<std::size_t>(fe::ScopeKind::Entity)] = false;
  fe::EpochRuntime runtime(options);
  const fe::CoordinatorEpoch stale(runtime.current_epoch().value() + 1);
  const fe::ScopeSet too_many =
      scopes({scope(fe::ScopeKind::Fabric, "fabric-a"), scope(fe::ScopeKind::Fabric, "fabric-b")});

  FE_REQUIRE_EQ(runtime
                    .register_participant(registration_request(
                        "publisher.order", fe::WorkerBootId::generate(), stale,
                        scopes({scope(fe::ScopeKind::Entity, "node-1")})))
                    .outcome,
                fe::RegistrationOutcome::StaleEpoch);
  FE_REQUIRE_EQ(runtime
                    .register_participant(registration_request("publisher.order", fe::WorkerBootId::generate(),
                                                               stale, too_many))
                    .outcome,
                fe::RegistrationOutcome::StaleEpoch);
  fe::RegisterParticipantRequest multi =
      registration_request("publisher.order", fe::WorkerBootId::generate(), stale);
  multi.policy = fe::IncarnationPolicy::MultiIncarnation;
  FE_REQUIRE_EQ(runtime.register_participant(multi).outcome, fe::RegistrationOutcome::StaleEpoch);

  (void)enlist(runtime, "publisher.order", fe::WorkerBootId::generate());
  FE_REQUIRE_EQ(runtime.retire_participant(retirement_of(runtime, "publisher.order")).outcome,
                fe::RetireOutcome::Retired);
  FE_REQUIRE_EQ(runtime
                    .register_participant(registration_request("publisher.order", fe::WorkerBootId::generate(),
                                                               runtime.current_epoch(), too_many))
                    .outcome,
                fe::RegistrationOutcome::RetiredParticipant);
}

FE_TEST(contract_authority, a_replacement_refused_by_a_limit_does_not_fence_the_incumbent) {
  RuntimeFixture fixture;
  std::vector<fe::WorkerBootId> boots;
  {
    fe::EpochRuntime runtime(runtime_options(fixture));
    for (int index = 0; index < 3; ++index) {
      boots.push_back(fe::WorkerBootId::generate());
      (void)enlist(runtime, "publisher.limit" + std::to_string(index), boots.back());
    }
  }
  fe::EpochRuntimeOptions options = attached_options(fixture);
  options.replacement_policy = fe::IncarnationReplacementPolicy::ReplaceIncumbent;
  options.limits.max_active_workers = 2;
  fe::EpochRuntime runtime(options);
  const fe::RegistrationResult refused = runtime.register_participant(
      registration_request("publisher.limit0", fe::WorkerBootId::generate(), runtime.current_epoch()));
  FE_REQUIRE_EQ(refused.outcome, fe::RegistrationOutcome::ResourceLimit);
  const auto view = runtime.query_participant(participant("publisher.limit0"));
  FE_REQUIRE(view.has_value() && view->has_active_incarnation);
  FE_REQUIRE_EQ(view->active_boot, boots.front());
  FE_REQUIRE(runtime.list_fences().empty());
}

FE_TEST(contract_authority, one_worker_boot_cannot_be_current_for_two_participants) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  (void)enlist(runtime, "publisher.first", boot);
  const std::vector<fe::RegisterParticipantRequest> batch = {
      registration_request("publisher.second", boot, runtime.current_epoch()),
      registration_request("publisher.third", fe::WorkerBootId::generate(), runtime.current_epoch())};
  const std::vector<fe::RegistrationResult> results = runtime.register_participants(batch);
  FE_REQUIRE_EQ(results.front().outcome, fe::RegistrationOutcome::ConflictingIncarnation);
  FE_REQUIRE_EQ(results.back().outcome, fe::RegistrationOutcome::Registered);
  FE_REQUIRE_EQ(runtime.list_participants().size(), std::size_t{2});
}

FE_TEST(contract_authority, a_batch_recognises_a_retained_fence_after_an_eviction_in_the_same_batch) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.replacement_policy = fe::IncarnationReplacementPolicy::ReplaceIncumbent;
  options.limits.max_recent_fences = 4;
  options.limits.max_fenced_boots_per_participant = 1;
  fe::EpochRuntime runtime(options);
  (void)spend(runtime, "publisher.other");
  const fe::WorkerBootId fenced = spend(runtime, "publisher.target");
  (void)spend(runtime, "publisher.other");
  (void)spend(runtime, "publisher.target");
  (void)enlist(runtime, "publisher.replaced", fe::WorkerBootId::generate());

  const fe::EpochGeneration generation = runtime.generation();
  const std::vector<fe::RegisterParticipantRequest> batch = {
      registration_request("publisher.replaced", fe::WorkerBootId::generate(), runtime.current_epoch()),
      registration_request("publisher.target", fenced, runtime.current_epoch())};
  const std::vector<fe::RegistrationResult> results = runtime.register_participants(batch);
  FE_REQUIRE_EQ(results.front().outcome, fe::RegistrationOutcome::Registered);
  FE_REQUIRE_EQ(results.back().outcome, fe::RegistrationOutcome::StaleWorkerBoot);
  FE_REQUIRE_EQ(runtime.generation().value(), generation.value() + 1);
  FE_REQUIRE(runtime.check_indexes());
}

// ---- texts and names that could be written but not loaded -----------------

FE_TEST(contract_authority, text_that_could_not_be_loaded_again_is_refused_by_every_operation) {
  RuntimeFixture fixture;
  const fe::BoundedText huge = fe::BoundedText::from_validated(std::string(5000, 'x'));
  {
    fe::EpochRuntimeOptions unusable = runtime_options(fixture);
    unusable.provenance = huge;
    expect_runtime_construction_fails(unusable);

    fe::EpochRuntime runtime(runtime_options(fixture));
    const fe::WorkerBootId boot = fe::WorkerBootId::generate();
    const fe::RegistrationResult registered = enlist(runtime, "publisher.text", boot);

    fe::GrantAuthorityRequest grant = grant_for(runtime, "publisher.text", boot, registered);
    grant.provenance = huge;
    FE_REQUIRE_EQ(runtime.grant_authority(grant).outcome, fe::GrantOutcome::MalformedRequest);
    fe::FenceWorkerRequest fenced = fence_of(runtime, "publisher.text", boot);
    fenced.note = huge;
    FE_REQUIRE_EQ(runtime.fence_worker(fenced).outcome, fe::FenceOutcome::MalformedRequest);
    fenced.note = fe::BoundedText::from_validated("line\nbreak");
    FE_REQUIRE_EQ(runtime.fence_worker(fenced).outcome, fe::FenceOutcome::MalformedRequest);
    fe::RetireParticipantRequest retire = retirement_of(runtime, "publisher.text");
    retire.note = huge;
    FE_REQUIRE_EQ(runtime.retire_participant(retire).outcome, fe::RetireOutcome::MalformedRequest);
    fe::RevokeAuthorityRequest revoke = revocation_of(runtime, fe::AuthorityGrantId::generate());
    revoke.note = huge;
    FE_REQUIRE_EQ(runtime.revoke_authority(revoke).outcome, fe::RevokeOutcome::MalformedRequest);
    fe::EpochAdvanceRequest advanced = advancement_of(runtime);
    advanced.provenance = huge;
    FE_REQUIRE_EQ(runtime.advance_epoch(advanced).outcome, fe::EpochAdvanceOutcome::MalformedRequest);
  }
  const fe::EpochRuntime reopened(runtime_options(fixture));
  FE_REQUIRE(reopened.query_participant(participant("publisher.text")).has_value());
}

FE_TEST(contract_authority, a_registration_that_could_not_be_loaded_again_is_refused) {
  RuntimeFixture fixture;
  {
    fe::EpochRuntime runtime(runtime_options(fixture));
    fe::RegisterParticipantRequest named =
        registration_request("publisher.name", fe::WorkerBootId::generate(), runtime.current_epoch());
    named.participant = fe::ParticipantId::from_validated("not an identifier");
    FE_REQUIRE_EQ(runtime.register_participant(named).outcome, fe::RegistrationOutcome::MalformedRequest);
    fe::ScopeSet subjectless;
    FE_REQUIRE(subjectless.insert(fe::AuthorityScope{}, 1));
    FE_REQUIRE_EQ(runtime
                      .register_participant(registration_request("publisher.scope", fe::WorkerBootId::generate(),
                                                                 runtime.current_epoch(), subjectless))
                      .outcome,
                  fe::RegistrationOutcome::MalformedRequest);
  }
  const fe::EpochRuntime reopened(runtime_options(fixture));
  FE_REQUIRE(reopened.list_participants().empty());
}

// ---- fencing --------------------------------------------------------------

FE_TEST(contract_authority, a_preventive_fence_outlives_the_fences_of_other_participants) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_recent_fences = 2;
  fe::EpochRuntime runtime(options);
  (void)spend(runtime, "publisher.guarded");
  const fe::WorkerBootId stolen = fe::WorkerBootId::generate();
  fence(runtime, "publisher.guarded", stolen);
  (void)spend(runtime, "publisher.busy");
  (void)spend(runtime, "publisher.busy");
  FE_REQUIRE_EQ(runtime
                    .register_participant(
                        registration_request("publisher.guarded", stolen, runtime.current_epoch()))
                    .outcome,
                fe::RegistrationOutcome::StaleWorkerBoot);
}

FE_TEST(contract_authority, a_replayed_fence_returns_the_recorded_incarnation) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  (void)enlist(runtime, "publisher.replay", boot);
  const fe::FenceWorkerRequest request = fence_of(runtime, "publisher.replay", boot);
  const fe::FenceResult first = runtime.fence_worker(request);
  FE_REQUIRE(first.incarnation.has_value());
  const fe::FenceResult replay = runtime.fence_worker(request);
  FE_REQUIRE_EQ(replay.outcome, first.outcome);
  FE_REQUIRE_EQ(replay.fence_generation, first.fence_generation);
  FE_REQUIRE_EQ(replay.incarnation, first.incarnation);
  const auto view = runtime.query_participant(participant("publisher.replay"));
  FE_REQUIRE(view.has_value());
  FE_REQUIRE_EQ(view->replay_hits, std::uint64_t{1});
}

FE_TEST(contract_authority, a_smaller_retention_setting_applies_to_the_next_write) {
  RuntimeFixture fixture;
  {
    fe::EpochRuntime runtime(runtime_options(fixture));
    for (int index = 0; index < 6; ++index) {
      (void)spend(runtime, "publisher.history");
    }
    FE_REQUIRE_EQ(runtime.list_fences().size(), std::size_t{6});
  }
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_recent_fences = 2;
  fe::EpochRuntime runtime(options);
  FE_REQUIRE_EQ(runtime.list_fences().size(), std::size_t{6});
  const fe::WorkerBootId last = spend(runtime, "publisher.history");
  const std::vector<fe::FenceRecord> retained = runtime.list_fences();
  FE_REQUIRE_EQ(retained.size(), std::size_t{2});
  FE_REQUIRE_EQ(retained.back().boot, last);
  FE_REQUIRE(runtime.check_indexes());
}

FE_TEST(contract_authority, a_live_redundant_incarnation_is_not_called_superseded) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.allow_multi_incarnation = true;
  fe::EpochRuntime runtime(options);
  fe::WorkerBootId second;
  for (int index = 0; index < 2; ++index) {
    fe::RegisterParticipantRequest request =
        registration_request("publisher.pair", fe::WorkerBootId::generate(), runtime.current_epoch());
    request.policy = fe::IncarnationPolicy::MultiIncarnation;
    FE_REQUIRE_EQ(runtime.register_participant(request).outcome, fe::RegistrationOutcome::Registered);
    second = request.boot;
  }
  const fe::FenceStatus status = runtime.query_fence(participant("publisher.pair"), second);
  FE_REQUIRE(!status.fenced);
  FE_REQUIRE(!status.superseded_by.has_value());
}

// ---- grants ---------------------------------------------------------------

FE_TEST(contract_authority, a_grant_does_not_excuse_a_stale_token_epoch) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.epoch", boot);
  const fe::AuthorityGrantId grant =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.epoch", boot, registered)));
  fe::ValidateAuthorityRequest request = question("publisher.epoch", boot, registered, grant);
  FE_REQUIRE_EQ(runtime.validate_authority(request).code, fe::AuthorityValidationCode::Current);
  request.token.epoch = fe::CoordinatorEpoch(registered.epoch.value() + 1);
  FE_REQUIRE_EQ(runtime.validate_authority(request).code, fe::AuthorityValidationCode::StaleEpoch);
}

FE_TEST(contract_authority, a_grant_is_not_usable_under_another_participant_identity) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.holder", boot);
  (void)enlist(runtime, "publisher.impostor", fe::WorkerBootId::generate());
  const fe::AuthorityGrantId grant =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.holder", boot, registered)));
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.impostor", boot, registered, grant)).code,
                fe::AuthorityValidationCode::StaleWorkerBoot);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.nobody", boot, registered, grant)).code,
                fe::AuthorityValidationCode::UnknownParticipant);
}

FE_TEST(contract_authority, a_boot_registered_again_after_pruning_inherits_no_grant) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_recent_fences = 1;
  options.limits.max_fenced_boots_per_participant = 1;
  fe::EpochRuntime runtime(options);
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult first = enlist(runtime, "publisher.again", boot);
  const fe::AuthorityGrantId grant =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.again", boot, first)));
  fence(runtime, "publisher.again", boot);
  (void)spend(runtime, "publisher.again");
  const fe::RegistrationResult second = enlist(runtime, "publisher.again", boot);
  FE_REQUIRE(second.incarnation > first.incarnation);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.again", boot, second, grant)).code,
                fe::AuthorityValidationCode::StaleWorkerBoot);
}

FE_TEST(contract_authority, a_grant_of_a_retired_participant_reports_the_retirement) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.gone", boot);
  const fe::AuthorityGrantId grant =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.gone", boot, registered)));
  FE_REQUIRE_EQ(runtime.retire_participant(retirement_of(runtime, "publisher.gone")).outcome,
                fe::RetireOutcome::Retired);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.gone", boot, registered, grant)).code,
                fe::AuthorityValidationCode::Retired);
}

FE_TEST(contract_authority, delegated_authority_ends_with_the_incarnation_that_delegated_it) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId delegator = fe::WorkerBootId::generate();
  const fe::WorkerBootId delegate = fe::WorkerBootId::generate();
  const fe::RegistrationResult from = enlist(runtime, "publisher.delegator", delegator);
  const fe::RegistrationResult to = enlist(runtime, "publisher.delegate", delegate);
  const fe::AuthorityGrantId parent =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.delegator", delegator, from)));
  const fe::AuthorityGrantId child =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.delegate", delegate, to, parent)));
  const fe::ValidateAuthorityRequest request = question("publisher.delegate", delegate, to, child);
  FE_REQUIRE_EQ(runtime.validate_authority(request).code, fe::AuthorityValidationCode::Current);

  fence(runtime, "publisher.delegator", delegator);
  FE_REQUIRE_EQ(runtime.validate_authority(request).code, fe::AuthorityValidationCode::StaleWorkerBoot);
  FE_REQUIRE_EQ(runtime.state().live_grant_count, std::size_t{0});
  FE_REQUIRE_EQ(
      runtime.grant_authority(grant_for(runtime, "publisher.delegate", delegate, to, child)).outcome,
      fe::GrantOutcome::DelegationRejected);
  // The delegate's own registration is untouched.
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.delegate", delegate, to)).code,
                fe::AuthorityValidationCode::Current);
}

FE_TEST(contract_authority, an_expected_generation_is_compared_whatever_number_the_grant_carries) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  std::vector<fe::RegisterParticipantRequest> batch;
  for (int index = 0; index < 5; ++index) {
    batch.push_back(registration_request("publisher.gen" + std::to_string(index),
                                         fe::WorkerBootId::generate(), runtime.current_epoch()));
  }
  const std::vector<fe::RegistrationResult> results = runtime.register_participants(batch);
  // The next committed generation numbers the grant; pick the participant whose
  // registration generation happens to be the same number.
  const std::size_t index = static_cast<std::size_t>(runtime.generation().value());
  FE_REQUIRE(index < results.size());
  const std::string name = batch[index].participant.value();
  const fe::GrantResult granted =
      runtime.grant_authority(grant_for(runtime, name, batch[index].boot, results[index]));
  FE_REQUIRE(granted.generation.has_value() && results[index].registration_generation.has_value());
  FE_REQUIRE_EQ(granted.generation->value(), results[index].registration_generation->value());
  fe::ValidateAuthorityRequest request =
      question(name, batch[index].boot, results[index], granted_id(granted));
  FE_REQUIRE_EQ(runtime.validate_authority(request).code, fe::AuthorityValidationCode::Current);
  request.expected_generation = fe::RegistrationGeneration(99);
  FE_REQUIRE_EQ(runtime.validate_authority(request).code, fe::AuthorityValidationCode::RevalidationRequired);
}

FE_TEST(contract_authority, grants_that_can_never_be_used_again_do_not_fill_the_bound) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_authority_grants = 2;
  fe::EpochRuntime runtime(options);
  fe::WorkerBootId boot = fe::WorkerBootId::generate();
  fe::RegistrationResult registered = enlist(runtime, "publisher.bound", boot);
  const fe::AuthorityGrantId parent =
      granted_id(runtime.grant_authority(grant_for(runtime, "publisher.bound", boot, registered)));
  (void)granted_id(runtime.grant_authority(grant_for(runtime, "publisher.bound", boot, registered, parent)));
  FE_REQUIRE_EQ(runtime.grant_authority(grant_for(runtime, "publisher.bound", boot, registered)).outcome,
                fe::GrantOutcome::ResourceLimit);

  // Revoking the parent ends both; the old epoch ends whatever comes after.
  FE_REQUIRE_EQ(runtime.revoke_authority(revocation_of(runtime, parent)).outcome, fe::RevokeOutcome::Revoked);
  for (int index = 0; index < 2; ++index) {
    (void)granted_id(runtime.grant_authority(grant_for(runtime, "publisher.bound", boot, registered)));
  }
  (void)advance(runtime);
  FE_REQUIRE_EQ(runtime.state().live_grant_count, std::size_t{0});
  boot = fe::WorkerBootId::generate();
  registered = enlist(runtime, "publisher.bound", boot);
  const fe::GrantAuthorityRequest last = grant_for(runtime, "publisher.bound", boot, registered);
  {
    const BrokenStore broken(fixture);
    FE_REQUIRE_THROWS(runtime.grant_authority(last));
  }
  FE_REQUIRE_EQ(runtime.list_grants().size(), std::size_t{2});
  (void)granted_id(runtime.grant_authority(last));
  FE_REQUIRE(runtime.list_grants().size() <= std::size_t{2});
  FE_REQUIRE(runtime.check_indexes());
  const fe::EpochRuntime reopened(options);
  FE_REQUIRE_EQ(reopened.state().live_grant_count, std::size_t{0});
}

// ---- sessions -------------------------------------------------------------

FE_TEST(contract_authority, a_stale_session_neither_blocks_nor_fences_a_later_incarnation) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::SessionBinding stale =
      binding_of("publisher.reattach", boot, enlist(runtime, "publisher.reattach", boot));
  FE_REQUIRE(runtime.bind_session(stale));
  (void)advance(runtime);

  const fe::RegistrationResult renewed = enlist(runtime, "publisher.reattach", boot);
  const fe::SessionBinding fresh = binding_of("publisher.reattach", boot, renewed);
  FE_REQUIRE(runtime.bind_session(fresh));
  FE_REQUIRE_EQ(runtime.close_session(stale.id, fe::SessionClosureReason::PeerDisconnect).outcome,
                fe::FenceOutcome::NoFenceRequired);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.reattach", boot, renewed)).code,
                fe::AuthorityValidationCode::Current);
  // The later incarnation still holds its session, and only that one ends it.
  FE_REQUIRE(!runtime.bind_session(binding_of("publisher.reattach", boot, renewed)));
  FE_REQUIRE_EQ(runtime.close_session(fresh.id, fe::SessionClosureReason::PeerDisconnect).outcome,
                fe::FenceOutcome::Fenced);
}

FE_TEST(contract_authority, closing_a_stale_session_does_not_fence_the_incarnation_that_followed) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId boot = fe::WorkerBootId::generate();
  const fe::SessionBinding stale =
      binding_of("publisher.follow", boot, enlist(runtime, "publisher.follow", boot));
  FE_REQUIRE(runtime.bind_session(stale));
  (void)advance(runtime);
  const fe::RegistrationResult renewed = enlist(runtime, "publisher.follow", boot);
  FE_REQUIRE_EQ(runtime.close_session(stale.id, fe::SessionClosureReason::PeerDisconnect).outcome,
                fe::FenceOutcome::NoFenceRequired);
  FE_REQUIRE_EQ(runtime.validate_authority(question("publisher.follow", boot, renewed)).code,
                fe::AuthorityValidationCode::Current);
}

FE_TEST(contract_authority, one_session_cannot_represent_two_incarnations) {
  RuntimeFixture fixture;
  fe::EpochRuntime runtime(runtime_options(fixture));
  const fe::WorkerBootId first = fe::WorkerBootId::generate();
  const fe::WorkerBootId second = fe::WorkerBootId::generate();
  const fe::SessionBinding held = binding_of("publisher.s1", first, enlist(runtime, "publisher.s1", first));
  fe::SessionBinding reused = binding_of("publisher.s2", second, enlist(runtime, "publisher.s2", second));
  reused.id = held.id;
  FE_REQUIRE(runtime.bind_session(held));
  FE_REQUIRE(!runtime.bind_session(reused));
  FE_REQUIRE_EQ(runtime.close_session(held.id, fe::SessionClosureReason::PeerDisconnect).outcome,
                fe::FenceOutcome::Fenced);
  FE_REQUIRE(runtime.query_fence(participant("publisher.s1"), first).fenced);
  FE_REQUIRE(!runtime.query_fence(participant("publisher.s2"), second).fenced);
}

FE_TEST(contract_authority, sessions_of_fenced_incarnations_do_not_fill_the_bound) {
  RuntimeFixture fixture;
  fe::EpochRuntimeOptions options = runtime_options(fixture);
  options.limits.max_sessions = 1;
  fe::EpochRuntime runtime(options);
  const fe::WorkerBootId dead = fe::WorkerBootId::generate();
  FE_REQUIRE(runtime.bind_session(binding_of("publisher.dead", dead, enlist(runtime, "publisher.dead", dead))));
  const fe::WorkerBootId alive = fe::WorkerBootId::generate();
  const fe::RegistrationResult registered = enlist(runtime, "publisher.alive", alive);
  FE_REQUIRE_THROWS(runtime.bind_session(binding_of("publisher.alive", alive, registered)));
  fence(runtime, "publisher.dead", dead);
  FE_REQUIRE_NO_THROW(runtime.bind_session(binding_of("publisher.alive", alive, registered)));
  const std::vector<fe::SessionBinding> sessions = runtime.active_sessions();
  FE_REQUIRE_EQ(sessions.size(), std::size_t{1});
  FE_REQUIRE_EQ(sessions.front().boot, alive);
}
