#include "arn/core/version.hpp"

namespace arn::core {

// CPPHTTPLIB_OPENSSL_SUPPORT comes from the arn_core_httplib target and is set
// only when the library is configured with ARN_CORE_WITH_TLS=ON.
bool tls_supported() noexcept {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    return true;
#else
    return false;
#endif
}

} // namespace arn::core
