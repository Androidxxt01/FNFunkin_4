// Audio decoding is out of scope for this cycle. The decoder classes exist so
// the Lime audio prims link; every stream reports failure to open.
#include <media/decoders/FlacDecoder.h>
#include <media/decoders/MP3Decoder.h>
#include <media/decoders/OggDecoder.h>
#include <media/decoders/OpusDecoder.h>
#include <media/decoders/WavDecoder.h>

namespace lime
{

#define PS4_DECODER(NAME) \
	NAME##Decoder::~NAME##Decoder() {} \
	bool NAME##Decoder::Open(Resource *) { return false; } \
	size_t NAME##Decoder::Decode(void *, size_t, AudioFormat) { return 0; } \
	bool NAME##Decoder::Rewind() { return false; } \
	bool NAME##Decoder::Seek(int64_t) { return false; } \
	bool NAME##Decoder::CanSeek() { return false; } \
	int64_t NAME##Decoder::Tell() { return 0; } \
	int64_t NAME##Decoder::Total() { return 0; }

	PS4_DECODER(Ogg)
	PS4_DECODER(Opus)
	PS4_DECODER(Flac)
	PS4_DECODER(MP3)
	PS4_DECODER(Wav)

} // namespace lime
