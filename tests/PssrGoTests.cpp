#include "graphics/native_gpu/upscaler/pssrGo.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sys/socket.h>
#include <unistd.h>

static void CheckFgOffer() {
	using namespace NativeUpscaler;
	using PssrLive::Phase;
	constexpr uint64_t id = 0x100000041ull;
	const PssrProof proof {id, PssrFgOffer::target, true, false, 3, false};
	const auto match = [](const PssrProof& p) { return PssrFgOffer::Match(id, 3, id, p, id, 7); };
	auto fg = match(proof);
	assert(fg.set == 3 && fg.generation == 7);
	assert(!PssrFgOffer::Match(id, 3, 65, proof, id, 7).generation);
	assert(!PssrFgOffer::Match(id, 3, id, proof, 65, 7).generation);
	assert(!PssrFgOffer::Match(id, 3, id, proof, id, 0).generation);
	for (int i = 0; i < 8; ++i) {
		auto p = proof;
		switch (i) {
			case 0: p.id = 65; break;
			case 1: p.guides = 4; break;
			case 2: p.camera = false; break;
			case 3: p.sampled = true; break;
			case 4: p.choice.dlss = false; break;
			case 5: p.choice.fg = false; break;
			case 6: p.choice.fg_lines = 2160; break;
			case 7: p.choice.height = 1440; break;
		}
		assert(!match(p).generation);
	}

	PssrLive::Transaction tx;
	tx.committed = tx.target = proof.choice;
	for (auto phase: {Phase::Boot, Phase::Verify, Phase::DrainFg, Phase::DrainHelper, Phase::Resize, Phase::Start, Phase::Failed}) {
		tx.phase = phase;
		assert(!fg.Current(tx, 7, 1, 1440, 1440));
	}
	tx.phase = Phase::Idle;
	assert(!fg.Current(tx, 8, 1, 1440, 1440));
	for (int state: {0, 2, 3}) assert(!fg.Current(tx, 7, state, 1440, 1440));
	assert(!fg.Current(tx, 7, 1, 2160, 2160));
	assert(!fg.Current(tx, 7, 1, 1440, 0));
	assert(fg.Current(tx, 7, 1, 1440, 1440));

	PssrGo go;
	int sends = 0;
	auto send = [&](int fd) { ++sends; return fd == 5; };
	go.Arm(id, 5, fg);
	assert(tx.Request({1080, true, false, 0}));
	assert(!go.Complete(id, true, 5, go.Fg().Current(tx, 7, 1, 1440, 1440), send));
	assert(!sends && go.Fg().set < 0);
	tx.phase = Phase::Idle;
	tx.target = tx.committed;
	go.Arm(id, 5, fg);
	assert(go.Complete(id, true, 5, go.Fg().Current(tx, 7, 1, 1440, 1440), send));
	assert(tx.Request({1080, false, true, 1440}));
	assert(!go.Complete(id, true, 5, true, send) && sends == 1);
	go.Arm(id + 1, 5);
	assert(go.Fg().set < 0 && !go.Fg().generation);
}

int main(int argc, char** argv) {
	CheckFgOffer();
	NativeUpscaler::PssrGo go;
	int sends = 0;
	auto send = [&](int fd) { assert(fd == 5); ++sends; return true; };
	for (int failure = 0; failure < 5; ++failure) {
		go.Arm(65, 5);
		if (failure == 0) go.Clear();
		assert(!go.Complete(failure == 1 ? 1 : 65, failure != 2, failure == 3 ? 6 : 5, failure != 4, send));
		assert(!go.Complete(65, true, 5, true, send));
	}
	go.Arm(65, 5);
	assert(!go.Complete(65, true, 5, true, [](int) { return false; }));
	assert(!go.Complete(65, true, 5, true, send));
	go.Arm(65, 5);
	assert(go.Complete(65, true, 5, true, send));
	assert(!go.Complete(65, true, 5, true, send));
	assert(sends == 1);

	// An unavailable nonblocking send does not consume the worker's PREP.
	for (bool full: {false, true}) {
		int deliveries = 0;
		go.Arm(66, 5);
		const bool sent = go.Complete(66, true, 5, true, [&](int) {
			if (full) { errno = EAGAIN; return false; }
			++deliveries;
			return true;
		});
		assert(sent != full);
		if (!sent) ++deliveries;
		assert(deliveries == 1 && !go.Complete(66, true, 5, true, send));
	}
	if (argc == 1) return 0;
	assert(argc == 2 && std::strcmp(argv[1], "--socket") == 0);
	// A full SEQPACKET queue must leave delivery to the worker. Check
	// that neither a partial message nor a second copy survives the retry.
	int fd[2];
	assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, fd) == 0);
	uint64_t packet[2] = {0, 0};
	auto deliver = [&](int sock) {
		return ::send(sock, packet, sizeof(packet), MSG_NOSIGNAL | MSG_DONTWAIT) == sizeof(packet);
	};
	int queued = 0;
	while (deliver(fd[0])) { ++queued; assert(queued < 65536); }
	if (!queued) { std::perror("SEQPACKET send"); return 1; }
	assert(queued > 0 && errno == EAGAIN);
	packet[1] = 66;
	go.Arm(66, fd[0]);
	assert(!go.Complete(66, true, fd[0], true, deliver) && errno == EAGAIN);
	uint64_t reply[2];
	for (int i = 0; i < queued; ++i) {
		assert(recv(fd[1], reply, sizeof(reply), 0) == sizeof(reply) && reply[1] == 0);
	}
	assert(deliver(fd[0])); // worker
	assert(!go.Complete(66, true, fd[0], true, deliver));
	packet[1] = 67;
	go.Arm(67, fd[0]);
	assert(go.Complete(67, true, fd[0], true, deliver));
	for (unsigned id = 66; id <= 67; ++id) {
		assert(recv(fd[1], reply, sizeof(reply), 0) == sizeof(reply) && reply[1] == id);
	}
	assert(recv(fd[1], reply, sizeof(reply), 0) < 0 && errno == EAGAIN);
	close(fd[0]);
	close(fd[1]);
}
