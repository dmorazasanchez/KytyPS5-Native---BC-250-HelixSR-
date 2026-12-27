#ifndef EMULATOR_SRC_LIBS_APRPIECES_H_
#define EMULATOR_SRC_LIBS_APRPIECES_H_

#include <algorithm>
#include <cstdint>

// How the APR engine (libAmpr.cpp) cuts a title's read into the pieces its workers read side by side.
namespace Libs::Apr {

inline constexpr uint64_t kPiece = 256u * 1024u;

// Where the piece that begins `at` bytes into a read of [file_offset, file_offset + size) ends, in bytes from the read's
// start. A plain file: at kPiece boundaries of the file. A file of an archive that is packed in blocks of `block` bytes
// (common/archive.h, GetArchiveBlocks) and begins `phase` bytes into one of them: between two blocks, so that none is
// fetched and unpacked for two pieces, and never with less than a block left behind.
inline constexpr uint64_t PieceEnd(uint64_t file_offset, uint64_t size, uint64_t at, uint32_t block, uint32_t phase) {
	if (block == 0) {
		return std::min(size, (file_offset + at) / kPiece * kPiece + kPiece - file_offset);
	}
	const uint64_t from = file_offset + phase;
	const uint64_t cut  = (from + at) / block * block + kPiece - from;
	return size <= cut || size - cut < block ? size : cut;
}

} // namespace Libs::Apr

#endif // EMULATOR_SRC_LIBS_APRPIECES_H_
