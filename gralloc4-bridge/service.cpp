#define LOG_TAG "gralloc4-bridge"

#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/IAllocator.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_status.h>
#include <android/hardware/graphics/allocator/4.0/IAllocator.h>
#include <android/hardware/graphics/mapper/4.0/types.h>
#include <cutils/native_handle.h>
#include <hidl/HidlTransportSupport.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace {

using ::aidl::android::hardware::graphics::allocator::AllocationError;
using ::aidl::android::hardware::graphics::allocator::AllocationResult;
using AidlIAllocator = ::aidl::android::hardware::graphics::allocator::IAllocator;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::hardware::hidl_handle;
using ::android::hardware::hidl_vec;
using HidlIAllocator = ::android::hardware::graphics::allocator::V4_0::IAllocator;
using MapperError = ::android::hardware::graphics::mapper::V4_0::Error;

constexpr const char* kAidlAllocatorService =
        "android.hardware.graphics.allocator.IAllocator/default";

MapperError mapAllocationError(int32_t error) {
    switch (static_cast<AllocationError>(error)) {
        case AllocationError::BAD_DESCRIPTOR:
            return MapperError::BAD_DESCRIPTOR;
        case AllocationError::NO_RESOURCES:
            return MapperError::NO_RESOURCES;
        case AllocationError::UNSUPPORTED:
            return MapperError::UNSUPPORTED;
        default:
            return MapperError::NO_RESOURCES;
    }
}

class Gralloc4BridgeAllocator : public HidlIAllocator {
  public:
    Return<void> allocate(const hidl_vec<uint8_t>& descriptor, uint32_t count,
                          allocate_cb _hidl_cb) override {
        std::vector<uint8_t> desc(descriptor.begin(), descriptor.end());
        AllocationResult result;

        auto allocator = getAidlAllocator();
        if (!allocator) {
            LOG(ERROR) << "Failed to connect to AIDL allocator service";
            _hidl_cb(MapperError::NO_RESOURCES, 0, {});
            return Void();
        }

        auto callAllocate = [&](const std::shared_ptr<AidlIAllocator>& proxy) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            return proxy->allocate(desc, static_cast<int32_t>(count), &result);
#pragma clang diagnostic pop
        };

        auto status = callAllocate(allocator);
        if (status.getStatus() == STATUS_DEAD_OBJECT) {
            clearAidlAllocator(allocator);
            allocator = getAidlAllocator();
            if (!allocator) {
                LOG(ERROR) << "Failed to reconnect to AIDL allocator service";
                _hidl_cb(MapperError::NO_RESOURCES, 0, {});
                return Void();
            }
            status = callAllocate(allocator);
        }

        if (!status.isOk()) {
            MapperError err = MapperError::NO_RESOURCES;
            if (status.getExceptionCode() == EX_SERVICE_SPECIFIC) {
                err = mapAllocationError(status.getServiceSpecificError());
            } else {
                LOG(ERROR) << "AIDL allocate failed: " << status.getDescription();
            }
            _hidl_cb(err, 0, {});
            return Void();
        }

        std::vector<native_handle_t*> rawHandles;
        rawHandles.reserve(result.buffers.size());
        hidl_vec<hidl_handle> hidlBuffers(result.buffers.size());

        for (size_t i = 0; i < result.buffers.size(); ++i) {
            native_handle_t* h = ::android::makeFromAidl(result.buffers[i]);
            rawHandles.push_back(h);
            hidlBuffers[i].setTo(h, /*shouldOwn=*/false);
        }

        _hidl_cb(MapperError::NONE, static_cast<uint32_t>(result.stride), hidlBuffers);

        for (native_handle_t* h : rawHandles) {
            native_handle_delete(h);
        }
        return Void();
    }

  private:
    std::shared_ptr<AidlIAllocator> getAidlAllocator() {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mAllocator) {
            ndk::SpAIBinder binder(AServiceManager_waitForService(kAidlAllocatorService));
            mAllocator = AidlIAllocator::fromBinder(binder);
        }
        return mAllocator;
    }

    void clearAidlAllocator(const std::shared_ptr<AidlIAllocator>& expected) {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mAllocator == expected) {
            mAllocator.reset();
        }
    }

    std::mutex mMutex;
    std::shared_ptr<AidlIAllocator> mAllocator;
};

}  // namespace

int main() {
    ::android::hardware::configureRpcThreadpool(4, true);

    ::android::sp<HidlIAllocator> allocator = new Gralloc4BridgeAllocator();
    if (allocator->registerAsService("default") != ::android::OK) {
        LOG(ERROR) << "Failed to register HIDL IAllocator@4.0 bridge service";
        return 1;
    }

    LOG(INFO) << "HIDL IAllocator@4.0 -> AIDL IAllocator bridge service ready";
    ::android::hardware::joinRpcThreadpool();
    return 0;
}
