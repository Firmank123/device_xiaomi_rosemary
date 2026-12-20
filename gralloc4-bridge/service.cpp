#define LOG_TAG "gralloc4-bridge"

#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <aidl/android/hardware/graphics/allocator/IAllocator.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_status.h>
#include <android/hardware/graphics/allocator/4.0/IAllocator.h>
#include <android/hardware/graphics/mapper/4.0/types.h>
#include <cutils/native_handle.h>
#include <hidl/HidlTransportSupport.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

namespace {

using ::aidl::android::hardware::graphics::allocator::AllocationError;
using ::aidl::android::hardware::graphics::allocator::AllocationResult;
using AidlBufferDescriptorInfo =
        ::aidl::android::hardware::graphics::allocator::BufferDescriptorInfo;
using AidlIAllocator = ::aidl::android::hardware::graphics::allocator::IAllocator;
using AidlBufferUsage = ::aidl::android::hardware::graphics::common::BufferUsage;
using AidlPixelFormat = ::aidl::android::hardware::graphics::common::PixelFormat;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::hardware::hidl_handle;
using ::android::hardware::hidl_vec;
using HidlIAllocator = ::android::hardware::graphics::allocator::V4_0::IAllocator;
using MapperError = ::android::hardware::graphics::mapper::V4_0::Error;

constexpr const char* kAidlAllocatorService =
        "android.hardware.graphics.allocator.IAllocator/default";
constexpr uint32_t kMapper4DescriptorHeader = 0x28;
constexpr size_t kMapper4DescriptorHeaderSize = 0x24;
constexpr size_t kAidlRawDescriptorSize = 0xa0;

template <typename T>
T readField(const std::vector<uint8_t>& buf, size_t offset) {
    T value{};
    std::memcpy(&value, buf.data() + offset, sizeof(T));
    return value;
}

// Decode the buffer descriptor produced by android.hardware.graphics.mapper@4.0-impl-mediatek.so:
//   [0x00..0x03] uint32_t magic (0x28)
//   [0x04..0x07] uint32_t width
//   [0x08..0x0b] uint32_t height
//   [0x0c..0x0f] uint32_t layerCount
//   [0x10..0x13] int32_t  format
//   [0x14..0x1b] uint64_t usage
//   [0x1c..0x23] uint64_t reservedSize
//   [0x24..end]  null-terminated ASCII name
bool decodeMapper4Descriptor(const std::vector<uint8_t>& desc, AidlBufferDescriptorInfo* out) {
    if (desc.size() < kMapper4DescriptorHeaderSize + 1) {
        return false;
    }
    if (readField<uint32_t>(desc, 0x00) != kMapper4DescriptorHeader) {
        return false;
    }

    const uint32_t width = readField<uint32_t>(desc, 0x04);
    const uint32_t height = readField<uint32_t>(desc, 0x08);
    const uint32_t layerCount = readField<uint32_t>(desc, 0x0c);
    const int32_t format = readField<int32_t>(desc, 0x10);
    const uint64_t usage = readField<uint64_t>(desc, 0x14);
    const uint64_t reservedSize = readField<uint64_t>(desc, 0x1c);

    constexpr uint32_t kMaxInt32 = static_cast<uint32_t>(std::numeric_limits<int32_t>::max());
    if (width == 0 || height == 0 || layerCount == 0 ||
        width > kMaxInt32 || height > kMaxInt32 || layerCount > kMaxInt32 ||
        reservedSize > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return false;
    }

    out->name.fill(0);
    const size_t avail = desc.size() - kMapper4DescriptorHeaderSize;
    const size_t maxCopy = std::min(avail, out->name.size() - 1);
    const void* nul = std::memchr(desc.data() + kMapper4DescriptorHeaderSize, '\0', maxCopy);
    const size_t copyLen = nul
            ? static_cast<const uint8_t*>(nul) - (desc.data() + kMapper4DescriptorHeaderSize)
            : maxCopy;
    if (copyLen > 0) {
        std::memcpy(out->name.data(), desc.data() + kMapper4DescriptorHeaderSize, copyLen);
    }

    out->width = static_cast<int32_t>(width);
    out->height = static_cast<int32_t>(height);
    out->layerCount = static_cast<int32_t>(layerCount);
    out->format = static_cast<AidlPixelFormat>(format);
    out->usage = static_cast<AidlBufferUsage>(static_cast<int64_t>(usage));
    out->reservedSize = static_cast<int64_t>(reservedSize);
    out->additionalOptions.clear();
    return true;
}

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
        AidlBufferDescriptorInfo info;
        const bool useAllocate2 = decodeMapper4Descriptor(desc, &info);
        if (!useAllocate2 && desc.size() != kAidlRawDescriptorSize) {
            LOG(ERROR) << "Unsupported buffer descriptor (size=" << desc.size() << ")";
            _hidl_cb(MapperError::BAD_DESCRIPTOR, 0, {});
            return Void();
        }

        AllocationResult result;

        auto allocator = getAidlAllocator();
        if (!allocator) {
            LOG(ERROR) << "Failed to connect to AIDL allocator service";
            _hidl_cb(MapperError::NO_RESOURCES, 0, {});
            return Void();
        }

        auto callAllocate = [&](const std::shared_ptr<AidlIAllocator>& proxy) {
            if (useAllocate2) {
                return proxy->allocate2(info, static_cast<int32_t>(count), &result);
            }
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
