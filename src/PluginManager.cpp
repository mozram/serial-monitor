#include "PluginManager.h"
#include <QDir>
#include <QCoreApplication>
#include <QDebug>

struct __attribute__((visibility("hidden"))) PluginManager::Impl {
    py::scoped_interpreter guard;
    QMap<QString, py::object> plugins;
    QMap<QString, py::object> modules;
    QStringList pluginNames;
    PyThreadState *mainThreadState = nullptr;
};

PluginManager& PluginManager::instance() {
    static PluginManager inst;
    return inst;
}

PluginManager::PluginManager() : m_impl(new Impl()) {
    refreshPlugins();
    m_impl->mainThreadState = PyEval_SaveThread();
}

PluginManager::~PluginManager() {
    if (m_impl->mainThreadState) {
        PyEval_RestoreThread(m_impl->mainThreadState);
    }
    delete m_impl;
}

void PluginManager::refreshPlugins() {
    py::gil_scoped_acquire gil;
    m_impl->plugins.clear();
    m_impl->modules.clear();
    
    QDir pluginsDir(QCoreApplication::applicationDirPath() + "/plugins");
    if (!pluginsDir.exists()) {
        pluginsDir.mkpath(".");
    }

    try {
        py::module_ sys = py::module_::import("sys");
        sys.attr("path").attr("append")(pluginsDir.absolutePath().toStdString());

        QStringList filters;
        filters << "*.py";
        for (const QString& fileName : pluginsDir.entryList(filters, QDir::Files)) {
            QString stem = fileName.section('.', 0, 0);
            try {
                py::module_ plugin = py::module_::import(stem.toStdString().c_str());
                if (py::hasattr(plugin, "decode_serial")) {
                    m_impl->plugins[stem] = plugin.attr("decode_serial");
                    m_impl->modules[stem] = plugin;
                    qDebug() << "Loaded plugin:" << stem;
                }
            } catch (const py::error_already_set& e) {
                qWarning() << "Failed to load plugin" << fileName << ":" << e.what();
            }
        }
    } catch (const py::error_already_set& e) {
        qWarning() << "Python error during refresh:" << e.what();
    }

    m_impl->pluginNames = m_impl->plugins.keys();
}

QStringList PluginManager::pluginNames() const {
    return m_impl->pluginNames;
}

QString PluginManager::decode(const QString& pluginName, const QByteArray& data) {
    py::gil_scoped_acquire gil;
    if (!m_impl->plugins.contains(pluginName)) return QString::fromUtf8(data);
    
    try {
        py::object result = m_impl->plugins[pluginName](py::bytes(data.data(), data.size()));
        return QString::fromStdString(py::str(result));
    } catch (const py::error_already_set& e) {
        return QString("ERROR [Plugin %1]: %2").arg(pluginName, e.what());
    }
}

QString PluginManager::decodeStream(const QString& pluginName, const QByteArray& data) {
    py::gil_scoped_acquire gil;
    if (!m_impl->plugins.contains(pluginName)) return QString::fromUtf8(data);
    if (!m_impl->modules.contains(pluginName)) return decode(pluginName, data);

    try {
        py::object module = m_impl->modules.value(pluginName);
        if (!py::hasattr(module, "decode_stream")) return decode(pluginName, data);

        py::object result = module.attr("decode_stream")(py::bytes(data.data(), data.size()));
        return QString::fromStdString(py::str(result));
    } catch (const py::error_already_set& e) {
        return QString("ERROR [Plugin %1]: %2").arg(pluginName, e.what());
    }
}

void PluginManager::resetStream(const QString& pluginName) {
    py::gil_scoped_acquire gil;
    if (!m_impl->modules.contains(pluginName)) return;

    try {
        py::object module = m_impl->modules.value(pluginName);
        if (py::hasattr(module, "reset_stream")) module.attr("reset_stream")();
    } catch (const py::error_already_set& e) {
        qWarning() << "Failed to reset stream state for plugin" << pluginName << ":" << e.what();
    }
}
