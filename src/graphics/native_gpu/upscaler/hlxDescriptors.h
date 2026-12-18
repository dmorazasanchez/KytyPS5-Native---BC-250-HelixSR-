#pragma once

#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

namespace NativeUpscaler {
// recvmsg installs SCM_RIGHTS descriptors even on a short, invalid or truncated
// reply. Take ownership before inspecting the payload. Reject any partial set.
template <size_t N>
bool TakeHlxDescriptors(msghdr& message, int (&fds)[N], size_t expected = N) {
	size_t count = 0;
	for (auto* c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) continue;
		const size_t bytes = c->cmsg_len - CMSG_LEN(0);
		for (size_t i = 0; i + sizeof(int) <= bytes; i += sizeof(int)) {
			int fd;
			std::memcpy(&fd, CMSG_DATA(c) + i, sizeof(fd));
			if (count < N) fds[count] = fd;
			else ::close(fd);
			++count;
		}
	}
	return expected <= N && count == expected && !(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
}
} // namespace NativeUpscaler
