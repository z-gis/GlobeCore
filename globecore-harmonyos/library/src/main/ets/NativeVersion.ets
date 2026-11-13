// NativeVersion.ets —— 引擎版本门面（对应 Android NativeVersion.kt，
// 实现见 engine core/Version.cpp、ohos/napi_globe_engine.cpp 的 nativeEngineVersion/BuildId 导出）。
//
// 值来自仓根 VERSION 文件 + git 提交状态，由构建期生成的 globecore_version.h 注入
// （规则见仓根 cmake/GlobeCoreVersion.cmake）；宿主关于页与日志据此判别装机产物出自哪次引擎改动。
import gc from 'libglobecore.so';

export class NativeVersion {

  /** 引擎版本号（如 "0.1.4.0"），与 HAR 版本前三段同源 */
  static engineVersion(): string {
    return gc.nativeEngineVersion();
  }

  /**
   * 引擎构建 ID（如 "0.1.4.0+g3ff3fd4-dirty"）：`-dirty` = 引擎源有未提交改动，
   * `+nogit` = 构建环境无 git（源码包）。版本号看 engineVersion()，排查装机产物用本串。
   */
  static engineBuildId(): string {
    return gc.nativeEngineBuildId();
  }
}
