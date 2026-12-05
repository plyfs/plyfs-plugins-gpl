#pragma once

/**
 * @file dokany_unmount_guard.h
 *
 * 严格单次 DokanRemoveMountPoint 生命周期守卫。
 *
 * 背景（dokan-dev/dokany#1335，影响 dokan2.sys 2.1.0 ~ 2.3.1）：
 *   dokan2.sys!DokanEventRelease 对 VCB_UNMOUNT_PENDING 的检查非原子，且在
 *   ExDeleteLookasideListEx 后未清零 LookasideListInitialized；若两条线程并发
 *   对同一挂载点发送 FSCTL_EVENT_RELEASE（DokanRemoveMountPoint），内核会重复
 *   删除同一 LookasideList 导致 IRQL_NOT_LESS_OR_EQUAL (0x0000000A) 蓝屏。
 *
 * 契约：
 *   1. 每个挂载生命周期内，允许触发 DokanRemoveMountPoint 的次数严格 <= 1；
 *   2. Starting 阶段（DokanMain 尚未回调 Mounted）收到的 stop() 仅记录意图，
 *      绝不抢先下发 DokanRemoveMountPoint，由 on_mounted() 唯一触发一次；
 *   3. Unmounting / Stopped 阶段（含驱动自发卸载、unmount()、析构重入）绝不再下发。
 */

#include <mutex>
#include <string>

namespace plyfs::frontends::dokany {

enum class DokanMountLifecycleState {
    Idle,
    Starting,
    Mounted,
    Unmounting,
    Stopped,
};

class DokanUnmountGuard {
public:
    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = DokanMountLifecycleState::Idle;
        stop_requested_ = false;
        remove_dispatched_ = false;
        mount_point_.clear();
    }

    /// 进入 DokanMain 前调用。若此前已收到 stop()，直接返回 false 跳过挂载。
    bool begin_start(const std::wstring &mount_point) {
        std::lock_guard<std::mutex> lk(mu_);
        mount_point_ = mount_point;
        if (stop_requested_) {
            state_ = DokanMountLifecycleState::Stopped;
            remove_dispatched_ = true;
            return false;
        }
        state_ = DokanMountLifecycleState::Starting;
        return true;
    }

    /// Dokan Mounted 回调时调用。
    /// 若 Starting 阶段已收到 stop()，返回 true 并输出本次唯一应卸载的挂载点；
    /// 否则进入 Mounted 并返回 false。
    bool on_mounted(const wchar_t *mounted_point, std::wstring *out_remove_mp) {
        std::lock_guard<std::mutex> lk(mu_);
        if (mounted_point && mounted_point[0] != L'\0') {
            mount_point_ = mounted_point;
        }
        if (state_ != DokanMountLifecycleState::Starting) {
            return false;
        }
        if (stop_requested_ && !remove_dispatched_ && !mount_point_.empty()) {
            state_ = DokanMountLifecycleState::Unmounting;
            remove_dispatched_ = true;
            if (out_remove_mp) *out_remove_mp = mount_point_;
            return true;
        }
        state_ = DokanMountLifecycleState::Mounted;
        return false;
    }

    /// 外部请求停止（stop() / unmount() / 析构）时调用。
    /// 仅当处于 Mounted 且尚未下发过卸载时返回 true 并输出唯一卸载目标。
    bool request_stop(std::wstring *out_remove_mp) {
        std::lock_guard<std::mutex> lk(mu_);
        stop_requested_ = true;
        if (state_ == DokanMountLifecycleState::Mounted &&
            !remove_dispatched_ && !mount_point_.empty()) {
            state_ = DokanMountLifecycleState::Unmounting;
            remove_dispatched_ = true;
            if (out_remove_mp) *out_remove_mp = mount_point_;
            return true;
        }
        return false;
    }

    /// Dokan Unmounted 回调时调用：内核已进入卸载流程，禁止后续再补发 remove。
    void on_unmounted() {
        std::lock_guard<std::mutex> lk(mu_);
        if (state_ != DokanMountLifecycleState::Stopped) {
            state_ = DokanMountLifecycleState::Unmounting;
        }
        remove_dispatched_ = true;
    }

    /// DokanMain 返回后调用：彻底封口，阻止后续 unmount() / 析构重复调用驱动。
    void on_run_exited() {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = DokanMountLifecycleState::Stopped;
        remove_dispatched_ = true;
    }

    DokanMountLifecycleState state() const {
        std::lock_guard<std::mutex> lk(mu_);
        return state_;
    }

    bool stop_requested() const {
        std::lock_guard<std::mutex> lk(mu_);
        return stop_requested_;
    }

    bool remove_dispatched() const {
        std::lock_guard<std::mutex> lk(mu_);
        return remove_dispatched_;
    }

private:
    mutable std::mutex mu_;
    DokanMountLifecycleState state_ = DokanMountLifecycleState::Idle;
    bool stop_requested_ = false;
    bool remove_dispatched_ = false;
    std::wstring mount_point_;
};

} // namespace plyfs::frontends::dokany
