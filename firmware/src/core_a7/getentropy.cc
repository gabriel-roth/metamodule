#include "drivers/stm32xx.h"
#include <cstddef>
#include <cstdint>

// Some builds of GCC's libstdc++ implement std::random_device with newlib's
// arc4random(), which needs this and kills the program if it fails.
// Good enough for making noise. Not for cryptography!
extern "C" int _getentropy(void *buf, size_t len) {
	static uint64_t state = 0;

	auto bytes = static_cast<uint8_t *>(buf);
	for (size_t i = 0; i < len; i++) {
		// splitmix64, stirred with the 24MHz timer
		state += 0x9E3779B97F4A7C15ull + PL1_GetCurrentPhysicalValue();
		auto z = state;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		bytes[i] = (uint8_t)((z ^ (z >> 31)) >> 24);
	}
	return 0;
}
