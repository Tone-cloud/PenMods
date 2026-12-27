// SPDX-License-Identifier: GPL-3.0-only
#include "MathServerRuntime.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QProcess>
#include <QProcessEnvironment>
#include <QAbstractSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>

namespace mod::chatbot {
namespace {
QString canonical(const QString& path) { return QFileInfo(path).canonicalFilePath(); }

// Prefer one device CJK font over resvg's loadSystemFonts scan. Each Resvg instance
// rebuilds its font database and walks every font installed on the pen; passing a
// single explicit font keeps MathJax's math paths and CJK \text{} working without
// that startup cost on every formula. mathjax-server validates the font with its
// "汉" ink probe and falls back to system fonts when this file is unusable.
QString explicitCjkFont() {
    const QStringList dirs     = {QStringLiteral("/usr/lib/fonts"), QStringLiteral("/usr/share/fonts")};
    const QStringList patterns = {
        QStringLiteral("NotoSansSC-Regular.otf"),
        QStringLiteral("NotoSansSC-*.otf"),
        QStringLiteral("NotoSansSC-*.ttf"),
        QStringLiteral("HYQiHei-*.ttf"),
        QStringLiteral("HYQiHei-*.otf")
    };
    for (const auto& dir : dirs) {
        for (const auto& pattern : patterns) {
            const auto entries = QDir(dir).entryList(QStringList{pattern}, QDir::Files, QDir::Name);
            for (const auto& name : entries) {
                const QString   path = dir + QLatin1Char('/') + name;
                const QFileInfo info(path);
                if (info.isReadable() && info.size() > 1024) return path;
            }
        }
    }
    return {};
}

QString explicitCjkFontDir() {
    for (const auto& dir : {QStringLiteral("/userdisk/PenMods"), QStringLiteral("/userdata/PenMods")}) {
        const auto cache = dir + QStringLiteral("/mathjax-font-cache");
        if (QDir().mkpath(cache) && QFileInfo(cache).isWritable()) return cache;
    }
    return {};
}

class OwnedMathProcess final : public QProcess {
public:
    explicit OwnedMathProcess(QObject* parent) : QProcess(parent) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        setChildProcessModifier([] { bindParent(); });
#endif
    }

private:
    static void bindParent() {
        const auto parent = getppid();
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || parent == 1 || getppid() != parent) _exit(127);
    }
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    void setupChildProcess() override { bindParent(); }
#endif
};
} // namespace

MathServerRuntime::MathServerRuntime(QString managedPath, Save save, QObject* parent, quint16 port)
: QObject(parent),
  mManagedPath(std::move(managedPath)),
  mSave(std::move(save)),
  mPort(port) {
    QDir root(QFileInfo(mManagedPath).absolutePath());
    root.cdUp();
    root.cdUp();
    mStoreRoot = root.absolutePath();
    mTransition.setInterval(50);
    connect(&mTransition, &QTimer::timeout, this, [this] { drive(); });
    if (QCoreApplication::instance())
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] { stop(); });
}

MathServerRuntime::~MathServerRuntime() {
    mWanted = false;
    mTransition.stop();
    if (mProcess) {
        disconnect(mProcess, nullptr, this, nullptr);
        mProcess->kill();
        delete mProcess.data();
    }
}

bool MathServerRuntime::installed() const {
    const QFileInfo file(mManagedPath);
    return file.isFile() && file.isExecutable();
}
bool    MathServerRuntime::enabled() const { return mConfig.value("enabled").toBool(false); }
QString MathServerRuntime::path() const { return installed() ? mManagedPath : QString(); }
bool   MathServerRuntime::running() const { return (mProcess && mProcess->state() == QProcess::Running && !mStopping) || mExternal; }
qint64 MathServerRuntime::processId() const { return mProcess ? mProcess->processId() : 0; }

void MathServerRuntime::state(const QString& text) {
    if (mStatus == text) return;
    mStatus = text;
    if (changed) changed();
}
void MathServerRuntime::error(const QString& text) {
    mWanted = false;
    if (!mProcess) mTransition.stop();
    // 同一个错误只上报一次：MathServerMonitor 探测定时器每 500ms 会重新调用 start()，
    // 重复 emit failed 会让聊天页每 500ms 弹一次错误 toast 并刷满日志。
    const bool repeated = (mStatus == text);
    state(text);
    if (failed && !repeated) failed(text);
}

// 端口被占时先确认占着它的到底是谁：如果是本项目健康的公式服务（例如上一个应用实例
// 遗留、尚未退出的 mathjax-server，/health 返回 status=ok），直接接管复用即可，没必要
// 报「端口被其他程序占用」；不是才当错误处理。
bool MathServerRuntime::hasHealthyLocalService() const {
    QTcpSocket   socket;
    socket.connectToHost(QHostAddress::LocalHost, mPort);
    if (!socket.waitForConnected(300)) return false;
    socket.write("GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    QByteArray    reply;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 1200 && reply.size() < 8192) {
        if (socket.bytesAvailable() == 0 && socket.state() != QAbstractSocket::ConnectedState) break;
        if (!socket.waitForReadyRead(100)) continue;
        reply += socket.readAll();
        if (reply.contains("\"status\":\"ok\"")) break;
    }
    return reply.contains("\"status\":\"ok\"");
}

bool MathServerRuntime::recognized(const QString& path) {
    if (QFileInfo(path).fileName() != "mathjax-server") return false;
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.read(4) == QByteArray("\177ELF", 4);
}

void MathServerRuntime::load(const QJsonObject& config) {
    const QString previous = path();
    mConfig                = config;
    mConfig.remove("server_path");
    mConfig.remove("server_source");
    if (mConfig != config && mSave && !mSave(mConfig))
        state("旧公式服务路径已停用，但配置清理未能保存");
    if (!previous.isEmpty() && canonical(previous) != canonical(path()) && recognized(previous))
        mRetiredPaths.append(canonical(previous));
    mRetiredPaths.removeDuplicates();
    if (canonical(previous) != canonical(path())) mRetirementStarted = false;
    if (selectionChanged) selectionChanged();
    if (!enabled()) stop();
    else if (mWanted || mProcess) start();
}

bool MathServerRuntime::commit(const QJsonObject& config) {
    if (config == mConfig) return true;
    if (!mSave || !mSave(config)) {
        state("无法保存公式服务设置，原选择保持不变");
        if (failed) failed(mStatus);
        return false;
    }
    load(config);
    return true;
}

bool MathServerRuntime::update(const QJsonObject& patch) {
    auto next = mConfig;
    if (patch.contains("enabled")) {
        if (!patch.value("enabled").isBool()) return false;
        next.insert("enabled", patch.value("enabled"));
    }
    return commit(next);
}

bool MathServerRuntime::setEnabled(bool value) {
    return update({
        {"enabled", value}
    });
}

MathServerRuntime::Identity MathServerRuntime::identity(qint64 pid) {
    Identity result;
    if (pid <= 1 || pid == getpid()) return result;
    QFile file(QString("/proc/%1/stat").arg(pid));
    if (!file.open(QIODevice::ReadOnly)) return result;
    const auto data   = file.readAll();
    const auto fields = data.mid(data.lastIndexOf(')') + 2).split(' ');
    if (fields.size() <= 19 || fields[0] == "Z" || fields[0] == "X") return result;
    const QString executable = QFileInfo(QString("/proc/%1/exe").arg(pid)).symLinkTarget();
    if (executable.isEmpty()) return result;
    result.pid        = pid;
    result.startTime  = fields[19];
    result.executable = executable;
    return result;
}
bool MathServerRuntime::sameProcess(const Identity& expected) {
    const auto actual = identity(expected.pid);
    return actual.pid && actual.startTime == expected.startTime && actual.executable == expected.executable;
}

QList<MathServerRuntime::Identity> MathServerRuntime::oldServers() const {
    QStringList exact = mRetiredPaths;
    if (recognized(path())) exact.append(canonical(path()));
    QString objects = canonical(mStoreRoot + "/objects");
    if (!objects.isEmpty()) objects += '/';
    QList<Identity> result;
    for (const auto& entry : QDir("/proc").entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool       ok  = false;
        const auto pid = entry.toLongLong(&ok);
        if (!ok || (mProcess && mProcess->processId() == pid)) continue;
        const auto process = identity(pid);
        if (!process.pid) continue;
        QString executable = process.executable;
        if (executable.endsWith(" (deleted)")) executable.chop(10);
        bool match = exact.contains(executable);
        if (!objects.isEmpty() && executable.startsWith(objects)) {
            const auto suffix  = executable.mid(objects.size()).split('/');
            match             |= suffix.size() == 2 && suffix[1] == "mathjax-server";
        }
        // The name alone is never enough: match an exact selected canonical path or
        // one immutable managed object, then verify ELF via the live proc executable.
        if (match && QFileInfo(executable).fileName() == "mathjax-server") {
            QFile image(QString("/proc/%1/exe").arg(pid));
            if (image.open(QIODevice::ReadOnly) && image.read(4) == QByteArray("\177ELF", 4)) result.append(process);
        }
    }
    return result;
}

bool MathServerRuntime::start() {
    const QString selected = canonical(path());
    if (!enabled() || selected.isEmpty() || !QFileInfo(selected).isExecutable() || !QFileInfo(selected).isFile()) {
        mWanted = false;
        drive();
        if (enabled()) error("所选公式服务不存在或不可执行");
        return false;
    }
    mWanted = true;
    if (mProcess && !mStopping && mRunningPath == selected) return true;
    if (mExternal && mRunningPath == selected) {
        // 之前接管的外部服务还活着就继续用；它已经退出的话清掉标记重新拉起。
        if (hasHealthyLocalService()) return true;
        mExternal = false;
        mRunningPath.clear();
    }
    drive();
    return mWanted;
}

void MathServerRuntime::stop() {
    mWanted = false;
    drive();
}

void MathServerRuntime::drive() {
    const QString selected = enabled() && mWanted ? canonical(path()) : QString();
    if (mProcess) {
        if (!mStopping && !selected.isEmpty() && mRunningPath == selected) return;
        if (!mStopping) {
            mStopping = true;
            mStoppingSince.start();
            mProcess->terminate();
            state("正在切换公式服务");
        } else if (mStoppingSince.elapsed() >= 1500) mProcess->kill();
        mTransition.start();
        return;
    }
    if (selected.isEmpty()) {
        mTransition.stop();
        mExternal = false;
        state("公式服务已停止");
        return;
    }
    if (mExternal) {
        if (mRunningPath == selected) return;
        mExternal = false;
        mRunningPath.clear();
    }
    if (!mRetirementStarted) {
        mRetiring          = oldServers();
        mRetirementStarted = true;
        mStoppingSince.start();
        for (const auto& process : mRetiring)
            if (sameProcess(process)) ::kill(pid_t(process.pid), SIGTERM);
    }
    bool remaining = false;
    for (const auto& process : mRetiring)
        if (sameProcess(process)) {
            remaining = true;
            if (mStoppingSince.elapsed() >= 1500) ::kill(pid_t(process.pid), SIGKILL);
        }
    if (remaining) {
        if (mStoppingSince.elapsed() > 3000) {
            error("旧公式服务无法退出，请稍后重试");
            return;
        }
        state("正在关闭旧公式服务");
        mTransition.start();
        return;
    }
    mTransition.stop();
    mRetirementStarted = false;
    mRetiring.clear();
    mRetiredPaths.clear();
    QTcpServer portProbe;
    if (!portProbe.listen(QHostAddress::Any, mPort)) {
        if (hasHealthyLocalService()) {
            // 端口上是健康的公式服务（多半是上一实例遗留未退出的）：接管复用，不报错。
            mExternal          = true;
            mRunningPath       = selected;
            mRetirementStarted = false;
            mRetiring.clear();
            mRetiredPaths.clear();
            mTransition.stop();
            state("公式服务已在运行（复用现有服务）");
            return;
        }
        error("公式服务端口已被其他程序占用；未终止无关进程");
        return;
    }
    portProbe.close();
    mExternal = false;
    auto* process = new OwnedMathProcess(this);
    mProcess      = process;
    mRunningPath  = selected;
    mStopping     = false;
    process->setProcessChannelMode(QProcess::ForwardedChannels);
    process->setWorkingDirectory(QFileInfo(selected).absolutePath());
    {
        auto env = QProcessEnvironment::systemEnvironment();
        if (env.value(QStringLiteral("MATHJAX_FONT")).isEmpty()
            && !QFileInfo(QStringLiteral("/userdata/PenMods/wqy-microhei.ttc")).isReadable()
            && !QFileInfo(QStringLiteral("/userdisk/PenMods/wqy-microhei.ttc")).isReadable()) {
            const auto font = explicitCjkFont();
            const auto fontDir = font.isEmpty() ? QString() : explicitCjkFontDir();
            if (!fontDir.isEmpty()) {
                env.insert(QStringLiteral("MATHJAX_FONT"), font);
                env.insert(QStringLiteral("MATHJAX_FONT_DIR"), fontDir);
                qInfo().noquote() << "[MathServer] using explicit CJK font:" << font << "dir=" << fontDir;
            }
        }
        process->setProcessEnvironment(env);
    }
    connect(process, &QProcess::started, this, [this, process] {
        if (mProcess == process && !mStopping) state("公式服务进程已启动，等待健康检查");
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError reason) {
        if (mProcess != process || mStopping) return;
        if (reason == QProcess::FailedToStart) {
            mProcess.clear();
            process->deleteLater();
            error("公式服务启动失败：" + process->errorString());
        }
    });
    connect(
        process,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, process](int, QProcess::ExitStatus) {
            if (mProcess != process) return;
            const bool switching = mStopping;
            mProcess.clear();
            mStopping = false;
            process->deleteLater();
            if (switching) QTimer::singleShot(0, this, [this] { drive(); });
            else error("公式服务已退出，请检查程序或端口后重试");
        }
    );
    state("正在启动公式服务");
    process->start(selected, QStringList{});
}

} // namespace mod::chatbot
