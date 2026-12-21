#include "nyxo/telegram/backend.h"

// Plain descriptions of the backend enums. Kept in the core library so the
// storage engine and diagnostics can name states without linking TDLib.

namespace nyxo::telegram {

std::string_view toString(ConnectionState state) {
    switch (state) {
        case ConnectionState::WaitingForNetwork: return "waiting_for_network";
        case ConnectionState::Connecting: return "connecting";
        case ConnectionState::Updating: return "updating";
        case ConnectionState::Ready: return "ready";
        case ConnectionState::Disconnected: return "disconnected";
    }
    return "unknown";
}

std::string_view toString(BackendError error) {
    switch (error) {
        case BackendError::None: return "none";
        case BackendError::NotAuthorized: return "not_authorized";
        case BackendError::NotConnected: return "not_connected";
        case BackendError::NotFound: return "not_found";
        case BackendError::RateLimited: return "rate_limited";
        case BackendError::Unauthorized: return "unauthorized";
        case BackendError::Cancelled: return "cancelled";
        case BackendError::Io: return "io";
        case BackendError::Remote: return "remote";
        case BackendError::Timeout: return "timeout";
        case BackendError::Unavailable: return "unavailable";
        case BackendError::Unknown: return "unknown";
    }
    return "unknown";
}

}  // namespace nyxo::telegram
