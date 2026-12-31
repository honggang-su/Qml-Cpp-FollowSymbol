# QmlCppFollowSymbol

Qt Creator 插件：在 QML 编辑器中从 QML 符号跳转到对应的 C++ 声明。

## 功能

- 在 `.qml` / `.js` 编辑器里支持 **F2** 和 **Ctrl+左键** 跳转。
- 支持 QML 成员调用（`obj.method()`）跳转到 C++ 成员函数声明。
- 支持 QML 属性访问（`obj.property`、`a.b.c` 属性链）跳转到 C++ 的 `Q_PROPERTY(...)` 声明；同时识别项目中的 `REGISTER_QML_PROPERTY(type, property, ...)` 宏注册属性（支持 `Q_GADGET` 值类型的多级属性链）。
- 支持以下 QML 名称到 C++ 的映射：
  - `qmlRegisterType<T>(..., "Name")`
  - `qmlRegisterSingletonInstance<T>(..., "Name", ...)`
  - `engine.rootContext()->setContextProperty("name", expr)`
  - `engine.addImageProvider("name", expr)`（支持 `QStringLiteral` / `QLatin1String` 包装及简单字符串宏）
- 跳转定位顺序：
  1. 通过 Qt Creator C++ 代码模型 `CppModelManager::snapshot()` 查找类/符号声明；
  2. 找不到时，对上下文属性和图像提供者按第二个参数末尾的标识符在注册文件里查找声明；
  3. 仍未命中时回退到 Qt Creator 内置的 QML Follow Symbol。
- 多工程独立索引：工程打开时为该工程建立索引，工程关闭时清理；C++ 文档变化（含未保存编辑）按 300ms 防抖增量更新，且只处理与注册/声明相关的文件。
- 在 `Application Output` 中输出带 `[QmlCppFollowSymbol]` 前缀的日志，包含索引构建耗时、跳转耗时与命中的目标。

## 目录结构

```
QmlCppFollowSymbol/
├── CMakeLists.txt
├── QmlCppFollowSymbol.json.in
├── LICENSE
├── README.md
└── src/
    ├── qmlcppfollowsymbolplugin.cpp
    ├── qmlcppfollowsymbolplugin.h
    ├── registrationindex.cpp
    └── registrationindex.h
```

## 构建

环境要求：

- Windows
- Qt Creator（开发验证环境为 Qt Creator 21 系列）
- Qt 6（CMake `find_package(Qt6 COMPONENTS Widgets REQUIRED)`）
- CMake 3.16+

`CMakeLists.txt` 中的 `CMAKE_PREFIX_PATH` 和 Qt Creator 路径是按开发机写的（`D:/Qt/Qt5.15.2/Tools/QtCreator`），请按本机安装位置调整。

在 Qt Creator 中打开 `CMakeLists.txt` 选择 kit 构建，产物为：

```
build/release/lib/qtcreator/plugins/QmlCppFollowSymbol.dll
```

## 使用

启动 Qt Creator 时通过 `-pluginpath` 指向包含插件的构建输出目录，或把 `QmlCppFollowSymbol.dll` 放到 Qt Creator 的插件目录。

在 QML 编辑器中把光标放到 QML 类型/上下文属性/图像提供者名称上，按 **F2** 或 **Ctrl+左键**。

## 许可证

本项目采用 **MIT 许可证 + “No Claude” 附加条款**（非标准 OSI 许可证）。完整条款见 [LICENSE](LICENSE)。
