// SPDX-License-Identifier: Apache-2.0
// Standalone SM-T733 location provider. Android's LocationManager owns policy.
#include <aidl/android/hardware/gnss/BnGnss.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

namespace aidl::android::hardware::gnss {
namespace {
using ndk::ScopedAStatus;
using ndk::ScopedFileDescriptor;
using Status = IGnssCallback::GnssStatusValue;
constexpr char kSocket[] = "/var/run/arc/t733-location/arc.sock";
constexpr char kService[] = "android.hardware.gnss.IGnss/default";
constexpr uid_t kAndroidSystem = 1000;

ScopedAStatus unsupported() {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus denied() {
    return ScopedAStatus::fromExceptionCode(EX_SECURITY);
}

bool systemCaller() {
    return AIBinder_getCallingUid() == kAndroidSystem;
}

template <typename T>
T word(const uint8_t* data) {
    static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
    T value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

bool locationFromFrame(const std::array<uint8_t, 32>& data, GnssLocation* location) {
    if (std::memcmp(data.data(), "T73G", 4) != 0) return false;
    const auto utc = word<int64_t>(data.data() + 4);
    const auto lat = word<double>(data.data() + 12);
    const auto lon = word<double>(data.data() + 20);
    const auto accuracy = word<float>(data.data() + 28);
    if (utc < 1577836800000LL || utc > 4102444800000LL || !(lat >= -90 && lat <= 90) ||
        !(lon >= -180 && lon <= 180) || !(accuracy > 0 && std::isfinite(accuracy))) return false;
    timespec stamp{};
    if (clock_gettime(CLOCK_BOOTTIME, &stamp) != 0) return false;
    location->gnssLocationFlags = GnssLocation::HAS_LAT_LONG | GnssLocation::HAS_HORIZONTAL_ACCURACY;
    location->latitudeDegrees = lat;
    location->longitudeDegrees = lon;
    location->horizontalAccuracyMeters = accuracy;
    location->timestampMillis = utc;
    location->elapsedRealtime.flags = ElapsedRealtime::HAS_TIMESTAMP_NS;
    location->elapsedRealtime.timestampNs = int64_t{stamp.tv_sec} * 1000000000 + stamp.tv_nsec;
    return true;
}

class Receiver final : public BnGnss {
  public:
    Receiver() : wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)),
                 death_(AIBinder_DeathRecipient_new(&died)) {
        AIBinder_DeathRecipient_setOnUnlinked(death_.get(), &unlinked);
    }

    bool run() {
        if (wake_.get() < 0) return false;
        std::thread([this] { worker(); }).detach();
        return true;
    }

    ScopedAStatus setCallback(const std::shared_ptr<IGnssCallback>& callback) override {
        if (!systemCaller()) return denied();
        if (!callback) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        {
            std::lock_guard lock(mutex_);
            resetLocked();
            auto cookie = std::make_unique<Cookie>(Cookie{this, registration_});
            auto* raw = cookie.release();
            if (AIBinder_linkToDeath(callback->asBinder().get(), death_.get(), raw) != STATUS_OK) {
                // Binder calls the unlink callback even when the link fails.
                return ScopedAStatus::fromServiceSpecificError(ERROR_GENERIC);
            }
            cookie_ = raw;
            callback_ = callback;
        }
        auto caps = callback->gnssSetCapabilitiesCb(IGnssCallback::CAPABILITY_SCHEDULING);
        if (!caps.isOk()) return caps;
        IGnssCallback::GnssSystemInfo info{};
        info.yearOfHw = 2021;
        info.name = "SM-T733 standalone GNSS";
        return callback->gnssSetSystemInfoCb(info);
    }

    ScopedAStatus start() override {
        if (!systemCaller()) return denied();
        std::lock_guard lock(mutex_);
        if (!callback_) return ScopedAStatus::fromServiceSpecificError(ERROR_INVALID_ARGUMENT);
        if (!active_) {
            active_ = true;
            notifyLocked();
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus stop() override {
        if (!systemCaller()) return denied();
        std::lock_guard lock(mutex_);
        if (active_) {
            active_ = false;
            // Close the host session immediately even if a Binder callback
            // is blocked. The worker alone owns and closes the descriptor.
            if (sessionFd_ >= 0) (void)shutdown(sessionFd_, SHUT_RDWR);
            notifyLocked();
        }
        return ScopedAStatus::ok();
    }

    ScopedAStatus close() override {
        if (!systemCaller()) return denied();
        std::lock_guard lock(mutex_);
        resetLocked();
        return ScopedAStatus::ok();
    }

    ScopedAStatus setPositionMode(const PositionModeOptions& options) override {
        if (!systemCaller()) return denied();
        if (options.mode != GnssPositionMode::STANDALONE || options.minIntervalMs < 0) {
            return ScopedAStatus::fromServiceSpecificError(ERROR_INVALID_ARGUMENT);
        }
        std::lock_guard lock(mutex_);
        intervalNs_ = int64_t{std::max(options.minIntervalMs, 1000)} * 1000000;
        single_ = options.recurrence == GnssPositionRecurrence::RECURRENCE_SINGLE;
        return ScopedAStatus::ok();
    }

    ScopedAStatus injectTime(int64_t, int64_t, int32_t) override { return unsupported(); }
    ScopedAStatus injectLocation(const GnssLocation&) override { return unsupported(); }
    ScopedAStatus injectBestLocation(const GnssLocation&) override { return unsupported(); }
    ScopedAStatus deleteAidingData(GnssAidingData) override { return unsupported(); }
    ScopedAStatus startSvStatus() override { return unsupported(); }
    ScopedAStatus stopSvStatus() override { return unsupported(); }
    ScopedAStatus startNmea() override { return unsupported(); }
    ScopedAStatus stopNmea() override { return unsupported(); }

    ScopedAStatus getExtensionPsds(std::shared_ptr<IGnssPsds>* out) override {
        *out = nullptr;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getExtensionGnssBatching(std::shared_ptr<IGnssBatching>* out) override {
        *out = nullptr;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>* out) override {
        *out = nullptr;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getExtensionGnssNavigationMessage(
            std::shared_ptr<IGnssNavigationMessageInterface>* out) override {
        *out = nullptr;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getExtensionMeasurementCorrections(
            std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>* out) override {
        *out = nullptr;
        return ScopedAStatus::ok();
    }
    ScopedAStatus getExtensionGnssConfiguration(std::shared_ptr<IGnssConfiguration>*) override {
        return unsupported();
    }
    ScopedAStatus getExtensionGnssMeasurement(std::shared_ptr<IGnssMeasurementInterface>*) override {
        return unsupported();
    }
    ScopedAStatus getExtensionGnssPowerIndication(std::shared_ptr<IGnssPowerIndication>*) override {
        return unsupported();
    }
    ScopedAStatus getExtensionAGnss(std::shared_ptr<IAGnss>*) override { return unsupported(); }
    ScopedAStatus getExtensionAGnssRil(std::shared_ptr<IAGnssRil>*) override { return unsupported(); }
    ScopedAStatus getExtensionGnssDebug(std::shared_ptr<IGnssDebug>*) override { return unsupported(); }
    ScopedAStatus getExtensionGnssVisibilityControl(
            std::shared_ptr<visibility_control::IGnssVisibilityControl>*) override { return unsupported(); }
    ScopedAStatus getExtensionGnssAntennaInfo(std::shared_ptr<IGnssAntennaInfo>*) override {
        return unsupported();
    }

  private:
    struct Cookie {
        Receiver* self;
        uint64_t registration;
    };

    static void died(void* data) {
        const auto& cookie = *static_cast<Cookie*>(data);
        auto& self = *cookie.self;
        std::lock_guard lock(self.mutex_);
        if (self.registration_ == cookie.registration) self.resetLocked();
    }

    static void unlinked(void* data) { delete static_cast<Cookie*>(data); }

    void resetLocked() {
        ++registration_;
        if (callback_) (void)AIBinder_unlinkToDeath(callback_->asBinder().get(), death_.get(), cookie_);
        cookie_ = nullptr;
        callback_.reset();
        active_ = false;
        if (sessionFd_ >= 0) (void)shutdown(sessionFd_, SHUT_RDWR);
        notifyLocked();
    }

    void notifyLocked() {
        ++generation_;
        uint64_t signal = 1;
        ssize_t len;
        do { len = write(wake_.get(), &signal, sizeof(signal)); } while (len < 0 && errno == EINTR);
        // An already signalled eventfd also wakes the worker.
    }

    static ScopedFileDescriptor connectHost() {
        ScopedFileDescriptor fd(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (fd.get() < 0) return {};
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        static_assert(sizeof(kSocket) <= sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, kSocket, sizeof(kSocket));
        if (::connect(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return {};
        ucred peer{};
        socklen_t len = sizeof(peer);
        if (getsockopt(fd.get(), SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0 || len != sizeof(peer) ||
            peer.uid != static_cast<uid_t>(65534)) return {};
        return fd;
    }

    void dropConnection(ScopedFileDescriptor& fd) {
        std::lock_guard lock(mutex_);
        sessionFd_ = -1;
        fd.set(-1);
    }

    void worker() {
        ScopedFileDescriptor fd;
        uint64_t generation = 0;
        int64_t lastNs = 0;
        std::shared_ptr<IGnssCallback> current;
        for (;;) {
            std::shared_ptr<IGnssCallback> next;
            uint64_t requested;
            {
                std::lock_guard lock(mutex_);
                requested = generation_;
                if (active_) next = callback_;
            }
            if (requested != generation) {
                dropConnection(fd);
                if (current) (void)current->gnssStatusCb(Status::SESSION_END);
                current.reset();
                lastNs = 0;
                generation = requested;
            }
            if (next && fd.get() < 0) {
                fd = connectHost();
                if (fd.get() >= 0) {
                    {
                        std::lock_guard lock(mutex_);
                        if (!active_ || generation != generation_) {
                            fd.set(-1);
                            continue;
                        }
                        sessionFd_ = fd.get();
                    }
                    current = next;
                    (void)current->gnssStatusCb(Status::SESSION_BEGIN);
                }
            }
            pollfd items[] = {{wake_.get(), POLLIN, 0}, {fd.get(), POLLIN, 0}};
            const int events = poll(items, 2, next && fd.get() < 0 ? 2000 : -1);
            if (events < 0 && errno == EINTR) continue;
            if (events < 0) return;
            if (items[0].revents) {
                uint64_t unused;
                (void)read(wake_.get(), &unused, sizeof(unused));
                continue;
            }
            if (!items[1].revents) continue;
            std::array<uint8_t, 32> raw;
            ssize_t bytes = recv(fd.get(), raw.data(), raw.size(), MSG_TRUNC);
            if (bytes <= 0) {
                if (bytes < 0 && errno == EINTR) continue;
                dropConnection(fd);
                if (current) (void)current->gnssStatusCb(Status::SESSION_END);
                current.reset();
                // Avoid a tight connect loop when the host provider is unavailable.
                (void)poll(items, 1, 2000);
                continue;
            }
            GnssLocation location{};
            if (bytes != static_cast<ssize_t>(raw.size()) || !locationFromFrame(raw, &location)) continue;
            const auto ns = location.elapsedRealtime.timestampNs;
            {
                std::lock_guard lock(mutex_);
                if (generation != generation_ || (lastNs && ns - lastNs < intervalNs_)) continue;
                if (single_) {
                    active_ = false;
                    (void)shutdown(fd.get(), SHUT_RDWR);
                    notifyLocked();
                }
            }
            lastNs = ns;
            (void)current->gnssLocationCb(location);
        }
    }

    ScopedFileDescriptor wake_;
    ndk::ScopedAIBinder_DeathRecipient death_;
    std::mutex mutex_;
    std::shared_ptr<IGnssCallback> callback_;
    Cookie* cookie_ = nullptr;
    uint64_t registration_ = 0;
    uint64_t generation_ = 0;
    int sessionFd_ = -1;
    int64_t intervalNs_ = 1000000000;
    bool active_ = false;
    bool single_ = false;
};
}  // namespace
}  // namespace aidl::android::hardware::gnss

int main() {
    const rlimit noCore{};
    if (setrlimit(RLIMIT_CORE, &noCore) != 0) return 1;
    auto receiver = ndk::SharedRefBase::make<aidl::android::hardware::gnss::Receiver>();
    if (AServiceManager_addService(receiver->asBinder().get(), aidl::android::hardware::gnss::kService)
            != EX_NONE || !receiver->run()) return 1;
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_joinThreadPool();
    return 1;
}
