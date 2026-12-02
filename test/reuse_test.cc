// Forces a slot's reuse between dump_callstacks()'s load of the slot's pthread and its load of the
// name, through the TRACEBACK_TEST_SEAMS hook. The handshakes use relaxed atomics only, so
// ThreadSanitizer sees no happens-before from a worker to the dump except the registry's own.
#include "traceback.h"

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <sched.h>
#include <string>

namespace traceback::test {
extern void (*between_loads)(std::size_t idx, pthread_t pthread);
}  // namespace traceback::test

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #cond); std::abort(); } } while (0)

constexpr auto relaxed = std::memory_order_relaxed;

static std::atomic<int> registered{0};
static std::atomic<int> cmd{0};
static std::atomic<int> ack{0};
static std::atomic<int> stop{0};
static pthread_t target;
static std::size_t target_idx;

static void reset() {
	registered.store(0, relaxed);
	cmd.store(0, relaxed);
	ack.store(0, relaxed);
	stop.store(0, relaxed);
}

static void spin_until(const std::atomic<int>& flag) {
	while (flag.load(relaxed) == 0) {
		sched_yield();
	}
}

// Runs the worker's reuse at the target slot, once, then lets the dump go on.
static void between(std::size_t idx, pthread_t pthread) {
	if (pthread == target && cmd.load(relaxed) == 0) {
		target_idx = idx;
		cmd.store(1, relaxed);
		spin_until(ack);
	}
}

// The name the dump shows for slot `idx`, or "" when the dump leaves the slot out.
static std::string shown_name(const std::string& dump, std::size_t idx) {
	std::string head = "<Thread " + std::to_string(idx) + ": ";
	auto pos = dump.find(head);
	if (pos == std::string::npos) {
		return "";
	}
	pos += head.size();
	return dump.substr(pos, dump.find_first_of(" >\x1b", pos) - pos);
}

// Compares in instrumented code, so ThreadSanitizer checks this read of the buffer.
static bool same_bytes(const char* buffer, const std::string& name) {
	for (std::size_t i = 0; i < name.size(); ++i) {
		if (buffer[i] != name[i]) {
			return false;
		}
	}
	return buffer[name.size()] == '\0';
}

// Case 1: the slot's own thread deregisters and registers again under a buffer it writes after
// deregistering. The pthread is the same, so the dump prints the slot, and only the claim CAS's
// release paired with the name load's acquire orders the new buffer before the dump reads it.
static char same_thread_names[2][8];

static void* same_thread_worker(void*) {
	same_thread_names[0][0] = 'a';
	traceback::register_thread(pthread_self(), same_thread_names[0]);
	registered.store(1, relaxed);
	spin_until(cmd);
	traceback::deregister_thread();
	same_thread_names[1][0] = 'b';
	traceback::register_thread(pthread_self(), same_thread_names[1]);
	ack.store(1, relaxed);
	spin_until(stop);
	traceback::deregister_thread();
	return nullptr;
}

static void test_same_thread_reregisters() {
	reset();
	CHECK(pthread_create(&target, nullptr, same_thread_worker, nullptr) == 0);
	spin_until(registered);
	traceback::test::between_loads = between;
	std::string dump = traceback::dump_callstacks();
	traceback::test::between_loads = nullptr;
	CHECK(cmd.load(relaxed) == 1);
	std::string shown = shown_name(dump, target_idx);
	bool same = same_bytes(same_thread_names[1], shown);
	stop.store(1, relaxed);
	pthread_join(target, nullptr);
	if (!same) {
		std::fprintf(stderr, "slot %zu shows '%s', not its new name 'b', in:\n%s", target_idx, shown.c_str(), dump.c_str());
	}
	CHECK(same);
	std::printf("same-thread re-registration OK: the dump names the slot by its new buffer\n");
}

// Case 2: the slot's thread deregisters and another thread claims the freed slot. The dump has
// the old owner's pthread and would print the new owner's name over it; it must skip the slot.
static char recycle_names[2][8];
static pthread_t newcomer;

static void* old_owner(void*) {
	recycle_names[0][0] = 'o';
	traceback::register_thread(pthread_self(), recycle_names[0]);
	registered.store(1, relaxed);
	spin_until(cmd);
	traceback::deregister_thread();
	ack.store(1, relaxed);
	spin_until(stop);
	return nullptr;
}

static std::atomic<int> newcomer_go{0};
static std::atomic<int> newcomer_done{0};

static void* newcomer_worker(void*) {
	spin_until(newcomer_go);
	recycle_names[1][0] = 'n';
	traceback::register_thread(pthread_self(), recycle_names[1]);
	newcomer_done.store(1, relaxed);
	spin_until(stop);
	traceback::deregister_thread();
	return nullptr;
}

static void between_recycle(std::size_t idx, pthread_t pthread) {
	if (pthread == target && cmd.load(relaxed) == 0) {
		target_idx = idx;
		cmd.store(1, relaxed);
		spin_until(ack);
		newcomer_go.store(1, relaxed);
		spin_until(newcomer_done);
	}
}

static void test_other_thread_recycles() {
	reset();
	CHECK(pthread_create(&target, nullptr, old_owner, nullptr) == 0);
	CHECK(pthread_create(&newcomer, nullptr, newcomer_worker, nullptr) == 0);
	spin_until(registered);
	traceback::test::between_loads = between_recycle;
	std::string dump = traceback::dump_callstacks();
	traceback::test::between_loads = nullptr;
	CHECK(cmd.load(relaxed) == 1);
	std::string during = shown_name(dump, target_idx);
	// The newcomer took the freed slot: the next dump names it there.
	std::string after = shown_name(traceback::dump_callstacks(), target_idx);
	stop.store(1, relaxed);
	pthread_join(target, nullptr);
	pthread_join(newcomer, nullptr);
	if (!during.empty() || after != "n") {
		std::fprintf(stderr, "slot %zu: during the reuse '%s' (want none), after '%s' (want 'n'); dump:\n%s", target_idx, during.c_str(), after.c_str(), dump.c_str());
	}
	CHECK(after == "n");
	CHECK(during.empty());
	std::printf("other-thread recycle OK: the dump skips a slot that changed owner\n");
}

int main() {
	struct sigaction sa{};
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sa.sa_sigaction = traceback::collect_callstack_sig_handler;
	CHECK(sigaction(SIGUSR2, &sa, nullptr) == 0);
	test_same_thread_reregisters();
	test_other_thread_recycles();
	std::printf("all traceback reuse tests passed\n");
}
