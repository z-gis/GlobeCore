package com.zys.globecore

/**
 * globecore 引擎版本门面：读 native 编译进去的版本号与构建 ID（符号实现见 cpp/jni/GlobeEngineJni.cpp）。
 *
 * 值来自仓库根 `VERSION` + git 提交状态，由构建期生成的 globecore_version.h 注入
 * （规则见仓根 cmake/GlobeCoreVersion.cmake），源码与构建配置均不再手工维护。
 * 宿主关于页/日志经本门面读取，用于判别装机产物究竟出自哪次引擎改动。
 */
object NativeVersion {

    init {
        // 与 NativeSrs 同口径：加载失败仅记录，后续 external 调用抛 UnsatisfiedLinkError 由调用方兜底
        try {
            System.loadLibrary("globecore")
        } catch (e: UnsatisfiedLinkError) {
            android.util.Log.e("NativeVersion", "Failed to load native library 'globecore'", e)
        }
    }

    /** 引擎版本号（如 `0.1.4.0`），与 AAR/Maven 坐标同源 */
    external fun engineVersion(): String

    /**
     * 引擎构建 ID（如 `0.1.4.0+g3ff3fd4-dirty`）：`-dirty` = 引擎源有未提交改动，
     * `+nogit` = 构建环境无 git（源码包）。关于页显示版本号，排查装机产物时用本串。
     */
    external fun engineBuildId(): String
}
