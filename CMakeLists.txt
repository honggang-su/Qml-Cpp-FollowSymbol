cmake_minimum_required(VERSION 3.16)

list(APPEND CMAKE_PREFIX_PATH "D:/Qt/Qt5.15.2/Tools/QtCreator/lib/cmake/QtCreator")

project(QmlCppFollowSymbol)

set(CMAKE_AUTOMOC ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(QtCreator REQUIRED COMPONENTS Core)
find_package(Qt6 COMPONENTS Widgets REQUIRED)

add_qtc_plugin(QmlCppFollowSymbol
    PLUGIN_DEPENDS
        QtCreator::Core
        QtCreator::TextEditor
        QtCreator::QmlJSEditor
        QtCreator::ProjectExplorer
        QtCreator::CppEditor
        QtCreator::LanguageClient
        QtCreator::ClangCodeModel
    DEPENDS
        Qt::Widgets
        QtCreator::ExtensionSystem
        QtCreator::LanguageServerProtocol
        QtCreator::QmlJS
        QtCreator::Utils
    SOURCES
        src/qmlcppfollowsymbolplugin.cpp
        src/qmlcppfollowsymbolplugin.h
        src/registrationindex.cpp
        src/registrationindex.h
)

get_target_property(QtCreatorCorePath QtCreator::Core LOCATION)
find_program(QtCreatorExecutable
    NAMES
        qtcreator "Qt Creator"
    PATHS
        "${QtCreatorCorePath}/../../../bin"
        "${QtCreatorCorePath}/../../../MacOS"
    NO_DEFAULT_PATH
)
if(QtCreatorExecutable)
    add_custom_target(RunQtCreator
        COMMAND ${QtCreatorExecutable} -pluginpath $<TARGET_FILE_DIR:QmlCppFollowSymbol>
        DEPENDS QmlCppFollowSymbol
    )
    set_target_properties(RunQtCreator PROPERTIES FOLDER "qtc_runnable")
endif()
