// Board flags supplied by the test build.
#if FREEINK_DEVICE_SILKSCREEN
namespace BoardConfig {
constexpr bool isSilkscreen() { return true; }
}  // namespace BoardConfig
#endif
