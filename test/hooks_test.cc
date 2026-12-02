// The opt-in hooks: the crash dumper (thread registry, SIGUSR2 handler, all-thread
// dump) and, unless a sanitizer owns the allocator, the throw-site tracker.
#include "traceback.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <exception>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#if defined(__linux__)
#include <ucontext.h>          // for getcontext; the junk-frame test is Linux-only
#endif

// Not CHECK(): the checks have side effects (pthread_create, sigaction), and a Release build drops assert.
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #cond); std::abort(); } } while (0)

static std::atomic<bool> stop{false};
static std::atomic<bool> ready{false};

static void* worker(void*) {
	traceback::thread_registration reg("hooks-worker");
	ready = true;
	while (!stop) {
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return nullptr;
}

// Fills the stack below the caller with one byte, so a read of a frame the dump never recorded sees the
// same value in the callstack and the snapshot, whatever the platform left there.
[[gnu::noinline]] static void poison_stack() {
	unsigned char junk[16384];
	std::memset(junk, 0x5a, sizeof(junk));
	asm volatile("" : : "r"(junk) : "memory");
}

static void test_dumper() {
	struct sigaction sa{};
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sa.sa_sigaction = traceback::collect_callstack_sig_handler;
	CHECK(sigaction(SIGUSR2, &sa, nullptr) == 0);

	traceback::register_thread(pthread_self(), "hooks-main");
	pthread_t thread;
	CHECK(pthread_create(&thread, nullptr, worker, nullptr) == 0);
	while (!ready) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	traceback::callstacks_snapshot();
	// The main thread's stack is shorter than the frame the dump compares on FreeBSD (main sits right on
	// __libc_start1); the poison makes that hold the same way here.
	poison_stack();
	std::string dump = traceback::dump_callstacks();
	// Both threads are registered; the sleeping worker is idle since the snapshot, so
	// only the main thread (which is dumping) prints a traceback.
	if (dump.find("hooks-main") == std::string::npos) {
		std::fprintf(stderr, "%s", dump.c_str());
	}
	CHECK(dump.find("total:2") != std::string::npos);
	CHECK(dump.find("hooks-main") != std::string::npos);
	CHECK(dump.find("Traceback") != std::string::npos);
	stop = true;
	pthread_join(thread, nullptr);
	std::printf("dumper OK: both threads registered, the active one traced\n");
}

// Threads register under names they write just before registering and deregister in a loop while this
// thread dumps: a dump that sees a slot sees its name, never a torn or stale one. Each registration uses a
// fresh buffer that is never rewritten, so only the registry's publication orders it before the dump's read
// (ThreadSanitizer reports a missing one).
constexpr int churn_threads = 4;  // one digit in the name
constexpr int churn_rounds = 4000;
static char churn_names[churn_threads][churn_rounds][24];
static std::atomic<int> churning{0};
static std::atomic<int> churn_progress[churn_threads];

// Writes "churn-T-K" by hand: instrumented stores ThreadSanitizer records, and no snprintf, whose locale lock
// a SIGUSR2 handler on macOS can deadlock against under ThreadSanitizer.
static void write_churn_name(char* out, int t, int k) {
	const char prefix[] = "churn-";
	for (char c : std::string_view(prefix)) {
		*out++ = c;
	}
	*out++ = static_cast<char>('0' + t);
	*out++ = '-';
	char digits[8];
	int n = 0;
	do {
		digits[n++] = static_cast<char>('0' + k % 10);
		k /= 10;
	} while (k);
	while (n) {
		*out++ = digits[--n];
	}
	*out = '\0';
}

static void* churn_worker(void* arg) {
	auto t = static_cast<int>(reinterpret_cast<std::intptr_t>(arg));
	for (int k = 0; k < churn_rounds; ++k) {
		write_churn_name(churn_names[t][k], t, k);
		churn_progress[t].store(k, std::memory_order_relaxed);
		{
			traceback::thread_registration reg(churn_names[t][k]);
			// A deadline, not sleep_for: on Linux a nanosleep that signals interrupt more often than its
			// timer slack (50 us) restarts with the slack added to what remains, and never ends.
			auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
			while (std::chrono::steady_clock::now() < until) {
				sched_yield();
			}
		}
		sched_yield();
	}
	churning.fetch_sub(1);
	while (!stop) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return nullptr;
}

// Reads the buffer byte by byte in instrumented code, so ThreadSanitizer checks the read against the write.
static bool same_name(const char* buffer, const std::string& name) {
	for (std::size_t i = 0; i < name.size(); ++i) {
		if (buffer[i] != name[i]) {
			return false;
		}
	}
	return buffer[name.size()] == '\0';
}

// Whether `name` is "churn-T-K" for a registration made so far, and equals that registration's buffer.
static bool is_churn_name(const std::string& name) {
	std::string_view rest(name);
	if (!rest.starts_with("churn-") || rest.size() < 9) {
		return false;
	}
	rest.remove_prefix(6);
	int t = rest[0] - '0';
	if (t < 0 || t >= churn_threads || rest[1] != '-') {
		return false;
	}
	rest.remove_prefix(2);
	int k = 0;
	for (char c : rest) {
		if (c < '0' || c > '9' || k >= churn_rounds) {
			return false;
		}
		k = k * 10 + (c - '0');
	}
	return k < churn_rounds && same_name(churn_names[t][k], name);
}

// Checks every thread name in a dump: "hooks-main" or a churn name whose buffer it is. A slot that changes
// owner while dumped is left out, never shown as "?".
static int check_dump_names(const std::string& dump) {
	int churn_seen = 0;
	for (auto pos = dump.find("<Thread "); pos != std::string::npos; pos = dump.find("<Thread ", pos + 1)) {
		auto colon = dump.find(": ", pos);
		CHECK(colon != std::string::npos);
		auto begin = colon + 2;
		auto end = dump.find_first_of(" >\x1b", begin);
		CHECK(end != std::string::npos);
		std::string name = dump.substr(begin, end - begin);
		if (name == "hooks-main") {
			continue;
		}
		if (!is_churn_name(name)) {
			std::fprintf(stderr, "unexpected thread name '%s' in:\n%s", name.c_str(), dump.c_str());
			std::abort();
		}
		++churn_seen;
	}
	return churn_seen;
}

static void test_name_churn() {
	stop = false;
	churning = churn_threads;
	std::vector<pthread_t> threads(churn_threads);
	for (int t = 0; t < churn_threads; ++t) {
		CHECK(pthread_create(&threads[t], nullptr, churn_worker, reinterpret_cast<void*>(static_cast<std::intptr_t>(t))) == 0);
	}
	int dumps = 0;
	int churn_seen = 0;
	auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (churning.load() > 0 || dumps == 0) {
		churn_seen += check_dump_names(traceback::dump_callstacks());
		++dumps;
		if (std::chrono::steady_clock::now() > give_up) {
			std::fprintf(stderr, "name churn stalled after %d dumps; rounds done per thread:", dumps);
			for (auto& k : churn_progress) {
				std::fprintf(stderr, " %d", k.load(std::memory_order_relaxed));
			}
			std::fprintf(stderr, " of %d\n", churn_rounds);
			std::abort();
		}
	}
	// Workers stay alive until every dump is done: a dump may still signal a thread it saw registered.
	stop = true;
	for (auto thread : threads) {
		pthread_join(thread, nullptr);
	}
	CHECK(churn_seen > 0);
	std::printf("name churn OK: %d dumps named %d churning threads, each by its own name\n", dumps, churn_seen);
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
// Code built without frame pointers keeps anything in rbp (x29): a thread interrupted there must not be
// followed through it. The handler runs on a registered thread with a context whose frame register is junk.
static void test_junk_frame_register() {
	static const unsigned long long junk[] = {
		0x7fffffffffffffffULL,   // misaligned
		0x7ffffffff000ULL,       // aligned, above any stack, unmapped
		0xfffffffffffffff0ULL,   // aligned, and its second word wraps the address space
	};
	traceback::register_thread(pthread_self(), "hooks-junk");
	for (auto value : junk) {
		ucontext_t uc;
		CHECK(getcontext(&uc) == 0);
#if defined(__x86_64__)
		uc.uc_mcontext.gregs[REG_RBP] = static_cast<greg_t>(value);
#else
		uc.uc_mcontext.regs[29] = value;
#endif
		// The handler can interrupt code between a failed call and its errno check: its own failed
		// mincore() on the unmapped frame must not show.
		errno = EDOM;
		traceback::collect_callstack_sig_handler(SIGUSR2, nullptr, &uc);
		CHECK(errno == EDOM);
	}
	std::printf("junk frame register OK: the handler does not follow it and keeps errno\n");
}
#endif

#if defined(TRACEBACK_THROW_HOOKS)
[[gnu::noinline]] static void thrower() {
	throw std::runtime_error("hooked");
}

static void test_throw_hooks() {
	try {
		thrower();
	} catch (...) {
		auto eptr = std::current_exception();
		void** callstack = traceback::exception_callstack(eptr);
		CHECK(callstack != nullptr);
		std::string text = traceback::traceback("thrower", __FILE__, __LINE__, callstack, 0);
		CHECK(!text.empty());
	}
	std::printf("throw hooks OK: the exception carries its throw-site callstack\n");
}
#endif

int main() {
	test_dumper();
	test_name_churn();
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
	test_junk_frame_register();
#endif
#if defined(TRACEBACK_THROW_HOOKS)
	test_throw_hooks();
#endif
	std::printf("all traceback hook tests passed\n");
}
