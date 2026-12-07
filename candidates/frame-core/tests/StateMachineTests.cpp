#include <worklets/StateMachines/AsyncCallMachine.h>
#include <worklets/StateMachines/ReleaseQueueMachine.h>
#include <worklets/StateMachines/RuntimeLifecycleMachine.h>
#include <worklets/StateMachines/RuntimeOwnershipMachine.h>

#include <atomic>
#include <cassert>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace worklets;

static int failures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
      failures++;                                                                \
    }                                                                            \
  } while (0)

#define CHECK_THROWS(expr)                                                                  \
  do {                                                                                      \
    bool threw = false;                                                                     \
    try {                                                                                   \
      (void)(expr);                                                                         \
    } catch (const std::logic_error &) {                                                    \
      threw = true;                                                                         \
    }                                                                                       \
    if (!threw) {                                                                           \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": expected throw: " #expr "\n"; \
      failures++;                                                                           \
    }                                                                                       \
  } while (0)

static void testLifecycleTransitionTable() {
  CHECK(RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Created, LifecycleState::Running));
  CHECK(RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Created, LifecycleState::Destroyed));
  CHECK(!RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Created, LifecycleState::Stopping));
  CHECK(RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Running, LifecycleState::Stopping));
  CHECK(RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Running, LifecycleState::Destroyed));
  CHECK(!RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Running, LifecycleState::Created));
  CHECK(RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Stopping, LifecycleState::Destroyed));
  CHECK(!RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Stopping, LifecycleState::Running));
  CHECK(!RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Destroyed, LifecycleState::Running));
  CHECK(!RuntimeLifecycleMachine::isLegalTransition(LifecycleState::Destroyed, LifecycleState::Created));

  // Worker full lifecycle
  {
    RuntimeLifecycleMachine m(RuntimeVariant::Worker);
    CHECK(m.isAlive() && m.acceptsJobs());
    CHECK_THROWS(m.apply(LifecycleEvent::StartHost));
    CHECK_THROWS(m.apply(LifecycleEvent::WorkerBeginJob));

    auto r1 = m.apply(LifecycleEvent::Schedule);
    CHECK(r1.accepted && r1.shouldStartThread && r1.nextState == LifecycleState::Running);
    CHECK(m.queuedJobs() == 1);

    auto r2 = m.apply(LifecycleEvent::Schedule);
    CHECK(r2.accepted && !r2.shouldStartThread && m.queuedJobs() == 2);

    auto r3 = m.apply(LifecycleEvent::WorkerBeginJob);
    CHECK(r3.accepted && m.queuedJobs() == 1);
    auto r4 = m.apply(LifecycleEvent::FinishJob);
    CHECK(r4.accepted && !r4.shouldDestroyNow);

    auto r5 = m.apply(LifecycleEvent::AbortOrTeardown);
    CHECK(r5.accepted && !r5.shouldDestroyNow && r5.nextState == LifecycleState::Stopping);
    CHECK(m.queuedJobs() == 0);
    CHECK(!m.isAlive() && !m.acceptsJobs());

    auto r6 = m.apply(LifecycleEvent::Schedule);
    CHECK(!r6.accepted && !r6.shouldStartThread && m.queuedJobs() == 0);

    auto r7 = m.apply(LifecycleEvent::WorkerStop);
    CHECK(r7.accepted && r7.shouldDestroyNow && r7.nextState == LifecycleState::Destroyed);
    CHECK(m.threadStatus() == ThreadStatus::Exited);
  }

  // Worker idle teardown
  {
    RuntimeLifecycleMachine m(RuntimeVariant::Worker);
    auto r = m.apply(LifecycleEvent::AbortOrTeardown);
    CHECK(r.accepted && r.shouldDestroyNow && r.nextState == LifecycleState::Destroyed);
    CHECK(m.threadStatus() == ThreadStatus::None);
  }

  // UI/RN in-flight teardown
  for (auto v : {RuntimeVariant::UI, RuntimeVariant::RN}) {
    RuntimeLifecycleMachine m(v);
    CHECK(!m.apply(LifecycleEvent::Schedule).accepted);
    CHECK(m.apply(LifecycleEvent::StartHost).nextState == LifecycleState::Running);
    CHECK(m.apply(LifecycleEvent::Schedule).accepted);
    CHECK(m.apply(LifecycleEvent::HostBeginJob).accepted);
    auto td = m.apply(LifecycleEvent::AbortOrTeardown);
    CHECK(td.accepted && !td.shouldDestroyNow && td.nextState == LifecycleState::Stopping);
    auto fin = m.apply(LifecycleEvent::FinishJob);
    CHECK(fin.accepted && fin.shouldDestroyNow && fin.nextState == LifecycleState::Destroyed);
  }

  // UI/RN idle teardown
  {
    RuntimeLifecycleMachine m(RuntimeVariant::UI);
    m.apply(LifecycleEvent::StartHost);
    auto td = m.apply(LifecycleEvent::AbortOrTeardown);
    CHECK(td.accepted && td.shouldDestroyNow && td.nextState == LifecycleState::Destroyed);
  }
}

static void testOwnershipTransitionTableAndDeadlock() {
  CHECK(RuntimeOwnershipCoordinator::isLegalTransition(OwnershipState::Idle, OwnershipState::Owned));
  CHECK(RuntimeOwnershipCoordinator::isLegalTransition(OwnershipState::Owned, OwnershipState::Idle));
  CHECK(RuntimeOwnershipCoordinator::isLegalTransition(OwnershipState::Idle, OwnershipState::Destroyed));
  CHECK(!RuntimeOwnershipCoordinator::isLegalTransition(OwnershipState::Owned, OwnershipState::Destroyed));
  CHECK(!RuntimeOwnershipCoordinator::isLegalTransition(OwnershipState::Destroyed, OwnershipState::Owned));

  RuntimeOwnershipCoordinator coord;
  auto r1 = coord.registerRuntime();
  auto r2 = coord.registerRuntime();

  CHECK(coord.acquire(r1) == AcquireStatus::Acquired);
  CHECK(coord.depthOf(r1) == 1);
  CHECK(coord.acquire(r1) == AcquireStatus::Acquired);
  CHECK(coord.depthOf(r1) == 2);
  coord.release(r1);
  CHECK(coord.depthOf(r1) == 1);
  CHECK(coord.stateOf(r1) == OwnershipState::Owned);
  coord.release(r1);
  CHECK(coord.depthOf(r1) == 0);
  CHECK(coord.stateOf(r1) == OwnershipState::Idle);

  // AB-BA deadlock detection
  std::atomic<bool> workerHoldsR2{false};
  std::atomic<AcquireStatus> workerR1Status{AcquireStatus::Destroyed};

  CHECK(coord.acquire(r1) == AcquireStatus::Acquired);
  std::thread worker([&]() {
    CHECK(coord.acquire(r2) == AcquireStatus::Acquired);
    workerHoldsR2.store(true);
    workerR1Status.store(coord.acquire(r1));
    if (workerR1Status.load() == AcquireStatus::Acquired) {
      coord.release(r1);
    }
    coord.release(r2);
  });

  while (!workerHoldsR2.load()) std::this_thread::yield();
  AcquireStatus mainStatus = coord.acquire(r2);
  if (mainStatus == AcquireStatus::Acquired) {
    coord.release(r2);
  }
  coord.release(r1);
  worker.join();
  CHECK(mainStatus == AcquireStatus::DeadlockDetected || workerR1Status.load() == AcquireStatus::DeadlockDetected);

  coord.destroyRuntime(r1);
  coord.destroyRuntime(r2);
  CHECK(coord.stateOf(r1) == OwnershipState::Destroyed);
  CHECK(coord.acquire(r1) == AcquireStatus::Destroyed);
}

static void testReleaseQueueTransitionTable() {
  CHECK(ReleaseQueueMachine<int>::isLegalTransition(ReleaseQueueState::Idle, ReleaseQueueState::WakeScheduled));
  CHECK(ReleaseQueueMachine<int>::isLegalTransition(ReleaseQueueState::WakeScheduled, ReleaseQueueState::Draining));
  CHECK(ReleaseQueueMachine<int>::isLegalTransition(ReleaseQueueState::Draining, ReleaseQueueState::Idle));
  CHECK(ReleaseQueueMachine<int>::isLegalTransition(ReleaseQueueState::Draining, ReleaseQueueState::WakeScheduled));
  CHECK(!ReleaseQueueMachine<int>::isLegalTransition(ReleaseQueueState::Idle, ReleaseQueueState::Draining));
  CHECK(!ReleaseQueueMachine<int>::isLegalTransition(ReleaseQueueState::Closed, ReleaseQueueState::Idle));

  ReleaseQueueMachine<int> q;
  CHECK(q.state() == ReleaseQueueState::Idle);
  CHECK(q.push(1) == true);
  CHECK(q.state() == ReleaseQueueState::WakeScheduled);
  CHECK(q.push(2) == false);
  CHECK(q.pendingCount() == 2);

  auto batch = q.drainStart();
  CHECK(batch.size() == 2 && batch[0] == 1 && batch[1] == 2);
  CHECK(q.state() == ReleaseQueueState::Draining);

  CHECK(q.push(3) == false);
  CHECK(q.drainComplete() == true);
  CHECK(q.state() == ReleaseQueueState::WakeScheduled);

  auto batch2 = q.drainStart();
  CHECK(batch2.size() == 1 && batch2[0] == 3);
  CHECK(q.drainComplete() == false);
  CHECK(q.state() == ReleaseQueueState::Idle);

  CHECK(q.push(4) == true);
  q.close();
  CHECK(q.state() == ReleaseQueueState::Closed);
  CHECK(q.pendingCount() == 0);
  CHECK(q.push(5) == false);
  CHECK(q.drainStart().empty());
}

static void testAsyncCallTransitionTable() {
  CHECK(AsyncCallMachine::isLegalTransition(AsyncCallState::Pending, AsyncCallState::Running));
  CHECK(AsyncCallMachine::isLegalTransition(AsyncCallState::Running, AsyncCallState::Settling));
  CHECK(AsyncCallMachine::isLegalTransition(AsyncCallState::Settling, AsyncCallState::Settled));
  CHECK(!AsyncCallMachine::isLegalTransition(AsyncCallState::Pending, AsyncCallState::Settled));
  CHECK(!AsyncCallMachine::isLegalTransition(AsyncCallState::Settled, AsyncCallState::Dropped));
  CHECK(!AsyncCallMachine::isLegalTransition(AsyncCallState::Dropped, AsyncCallState::Settled));

  {
    AsyncCallMachine m;
    auto r1 = m.apply(AsyncCallEvent::StartRun);
    CHECK(r1.accepted && r1.nextState == AsyncCallState::Running);
    auto r2 = m.apply(AsyncCallEvent::FinishRun, true);
    CHECK(r2.accepted && r2.shouldPostSettle && r2.nextState == AsyncCallState::Settling);
    auto r3 = m.apply(AsyncCallEvent::SettleOnCaller, true);
    CHECK(r3.accepted && r3.shouldExecuteSettle && r3.shouldReleasePromise && r3.nextState == AsyncCallState::Settled);
    auto r4 = m.apply(AsyncCallEvent::SettleOnCaller, true);
    CHECK(!r4.accepted && !r4.shouldExecuteSettle);
  }

  {
    AsyncCallMachine m;
    m.apply(AsyncCallEvent::StartRun);
    m.apply(AsyncCallEvent::FinishRun, true);
    auto r = m.apply(AsyncCallEvent::CallerDestroyOrReload);
    CHECK(r.accepted && r.shouldReleasePromise && r.nextState == AsyncCallState::Dropped);
    auto late = m.apply(AsyncCallEvent::SettleOnCaller, false);
    CHECK(!late.accepted && !late.shouldExecuteSettle);
  }

  {
    AsyncCallMachine m;
    auto r = m.apply(AsyncCallEvent::TargetAbortOrDestroy, true);
    CHECK(r.accepted && r.shouldPostSettle && r.nextState == AsyncCallState::Settling);
    auto s = m.apply(AsyncCallEvent::SettleOnCaller, true);
    CHECK(s.accepted && s.shouldExecuteSettle && s.nextState == AsyncCallState::Settled);
  }
}

int main() {
  testLifecycleTransitionTable();
  testOwnershipTransitionTableAndDeadlock();
  testReleaseQueueTransitionTable();
  testAsyncCallTransitionTable();
  if (failures > 0) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "All state machine transition-table tests passed!\n";
  return 0;
}
