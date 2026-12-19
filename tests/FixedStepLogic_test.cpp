#include "test_framework.h"

#include "core/FixedStepLogic.h"

using namespace dvb::FixedStepLogic;

TEST_CASE("a fixed frame rate becomes the engine's per-frame step")
{
	CHECK(ClampFor(60) == 1000.0f / 60.0f);
	CHECK(ClampFor(20) == 50.0f);
	CHECK(ClampFor(0) == 0.0f);
}

TEST_CASE("a step goes into the engine's delta history in seconds")
{
	CHECK(DeltaSecondsFor(ClampFor(20)) == 0.05f);
}

TEST_CASE("a fixed step holds while its owner runs and is restored after")
{
	const Lease lease{ ClampFor(30), 0.0f };
	CHECK(Decide(lease, lease.ours, Owner::kRunning) == Action::kHold);
	CHECK(Decide(lease, lease.ours, Owner::kFinished) == Action::kRestore);
	CHECK(Decide(lease, lease.ours, Owner::kAbandoned) == Action::kAbandon);
}

TEST_CASE("a fixed step that something else rewrote is never written back")
{
	const Lease lease{ ClampFor(30), ClampFor(60) };
	CHECK(Decide(lease, 0.0f, Owner::kRunning) == Action::kLost);
	CHECK(Decide(lease, ClampFor(60), Owner::kFinished) == Action::kLost);
	CHECK(Decide(lease, ClampFor(60), Owner::kAbandoned) == Action::kLost);
}

TEST_CASE("fixed step outcomes have names")
{
	CHECK(OutcomeName(Outcome::kHolding, true) == "holding");
	CHECK(OutcomeName(Outcome::kHolding, false) == "restoring");
	CHECK(OutcomeName(Outcome::kRestored, false) == "restored");
	CHECK(OutcomeName(Outcome::kAbandoned, false) == "abandoned");
	CHECK(OutcomeName(Outcome::kLost, true) == "lost");
}
