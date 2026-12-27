# SPDX-License-Identifier: GPL-2.0
# Production JM v11.38 only. Clock and supply ownership is outside kbase.
ccflags-y += -I$(srctree)/$(src) -I$(srctree)/$(src)/include
ccflags-y += -I$(srctree)/$(src)/.. -I$(srctree)/$(src)/platform/mt6877
ccflags-y += -DMALI_CUSTOMER_RELEASE=1 -DMALI_USE_CSF=0
ccflags-y += -DMALI_KERNEL_TEST_API=0 -DMALI_UNIT_TEST=0 -DMALI_COVERAGE=0
ccflags-y += -DMALI_RELEASE_NAME='"r32p1-00bet5"'
ccflags-y += -DMALI_JIT_PRESSURE_LIMIT_BASE=1 -DMALI_INCREMENTAL_RENDERING=0
ccflags-y += -DMALI_KBASE_BUILD -DMALI_PLATFORM_DIR=mt6877 -DSHADER_PWR_CTL_WA
ccflags-y += -DMALI_KBASE_PLATFORM_PATH=../../$(src)/platform/mt6877

obj-$(CONFIG_BL8000_GPU_JM) += mali_kbase.o
mali_kbase-y := bl-jm.o
mali_kbase-y += mali_kbase_cache_policy.o
mali_kbase-y += mali_kbase_ccswe.o
mali_kbase-y += mali_kbase_mem.o
mali_kbase-y += mali_kbase_mem_pool_group.o
mali_kbase-y += mali_kbase_native_mgm.o
mali_kbase-y += mali_kbase_ctx_sched.o
mali_kbase-y += mali_kbase_gpuprops.o
mali_kbase-y += mali_kbase_pm.o
mali_kbase-y += mali_kbase_config.o
mali_kbase-y += mali_kbase_vinstr.o
mali_kbase-y += mali_kbase_hwcnt.o
mali_kbase-y += mali_kbase_hwcnt_gpu.o
mali_kbase-y += mali_kbase_hwcnt_legacy.o
mali_kbase-y += mali_kbase_hwcnt_types.o
mali_kbase-y += mali_kbase_hwcnt_virtualizer.o
mali_kbase-y += mali_kbase_softjobs.o
mali_kbase-y += mali_kbase_hw.o
mali_kbase-y += mali_kbase_debug.o
mali_kbase-y += mali_kbase_mem_linux.o
mali_kbase-y += mali_kbase_core_linux.o
mali_kbase-y += mali_kbase_disjoint_events.o
mali_kbase-y += mali_kbase_smc.o
mali_kbase-y += mali_kbase_mem_pool.o
mali_kbase-y += mali_kbase_strings.o
mali_kbase-y += mali_power_gpu_frequency_trace.o
mali_kbase-y += mali_kbase_trace_gpu_mem.o
mali_kbase-y += mali_kbase_fence_ops.o
mali_kbase-y += mali_kbase_sync_file.o
mali_kbase-y += mali_kbase_sync_common.o
mali_kbase-y += mali_kbase_fence.o
mali_kbase-y += mali_kbase_jm.o
mali_kbase-y += mali_kbase_hwcnt_backend_jm.o
mali_kbase-y += mali_kbase_dummy_job_wa.o
mali_kbase-y += mali_kbase_event.o
mali_kbase-y += mali_kbase_jd.o
mali_kbase-y += mali_kbase_js.o
mali_kbase-y += mali_kbase_js_ctx_attr.o
mali_kbase-y += mali_kbase_kinstr_jm.o
mali_kbase-y += context/mali_kbase_context.o
mali_kbase-y += context/backend/mali_kbase_context_jm.o
mali_kbase-y += device/mali_kbase_device.o
mali_kbase-y += device/mali_kbase_device_hw.o
mali_kbase-y += device/backend/mali_kbase_device_jm.o
mali_kbase-y += device/backend/mali_kbase_device_hw_jm.o
mali_kbase-y += gpu/mali_kbase_gpu.o
mali_kbase-y += gpu/backend/mali_kbase_gpu_fault_jm.o
mali_kbase-y += mmu/mali_kbase_mmu.o
mali_kbase-y += mmu/mali_kbase_mmu_hw_direct.o
mali_kbase-y += mmu/mali_kbase_mmu_mode_aarch64.o
mali_kbase-y += mmu/backend/mali_kbase_mmu_jm.o
mali_kbase-y += tl/mali_kbase_timeline.o
mali_kbase-y += tl/mali_kbase_timeline_io.o
mali_kbase-y += tl/mali_kbase_tlstream.o
mali_kbase-y += tl/mali_kbase_tracepoints.o
mali_kbase-y += tl/backend/mali_kbase_timeline_jm.o
mali_kbase-y += thirdparty/mali_kbase_mmap.o
mali_kbase-y += backend/gpu/mali_kbase_cache_policy_backend.o
mali_kbase-y += backend/gpu/mali_kbase_gpuprops_backend.o
mali_kbase-y += backend/gpu/mali_kbase_irq_linux.o
mali_kbase-y += backend/gpu/mali_kbase_js_backend.o
mali_kbase-y += backend/gpu/mali_kbase_pm_backend.o
mali_kbase-y += backend/gpu/mali_kbase_pm_driver.o
mali_kbase-y += backend/gpu/mali_kbase_pm_metrics.o
mali_kbase-y += backend/gpu/mali_kbase_pm_ca.o
mali_kbase-y += backend/gpu/mali_kbase_pm_always_on.o
mali_kbase-y += backend/gpu/mali_kbase_pm_coarse_demand.o
mali_kbase-y += backend/gpu/mali_kbase_pm_policy.o
mali_kbase-y += backend/gpu/mali_kbase_time.o
mali_kbase-y += backend/gpu/mali_kbase_l2_mmu_config.o
mali_kbase-y += backend/gpu/mali_kbase_clk_rate_trace_mgr.o
mali_kbase-y += backend/gpu/mali_kbase_instr_backend.o
mali_kbase-y += backend/gpu/mali_kbase_jm_as.o
mali_kbase-y += backend/gpu/mali_kbase_jm_hw.o
mali_kbase-y += backend/gpu/mali_kbase_jm_rb.o
