#include <QtTest>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>

#include "backend.h"
#include "ffmpeg.h"
#include "filepicker.h"
#include "thumbprovider.h"
#include "thumbworker.h"
#ifndef Q_OS_LINUX
#include "nativefilepicker.h"
#endif

class FakeFilePicker : public FilePicker {
    Q_OBJECT

public:
    int openCount = 0;
    int exportCount = 0;
    QUrl lastSuggestedUrl;
    double lastStart = 0;
    double lastEnd = 0;
    QList<int> lastScaleHeights;

    void openVideo() override { ++openCount; }

    void exportVideo(const QUrl &suggestedUrl, double start, double end,
                     const QList<int> &scaleHeights) override {
        ++exportCount;
        lastSuggestedUrl = suggestedUrl;
        lastStart = start;
        lastEnd = end;
        lastScaleHeights = scaleHeights;
    }
};

class EnvVarGuard {
public:
    explicit EnvVarGuard(const char *name)
        : m_name(name), m_oldValue(qgetenv(name)), m_hadValue(qEnvironmentVariableIsSet(name)) {}

    ~EnvVarGuard() {
        if (m_hadValue)
            qputenv(m_name.constData(), m_oldValue);
        else
            qunsetenv(m_name.constData());
    }

private:
    QByteArray m_name;
    QByteArray m_oldValue;
    bool m_hadValue;
};

class ShortcutBackend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QUrl source READ source NOTIFY infoChanged)
    Q_PROPERTY(double duration READ duration NOTIFY infoChanged)
    Q_PROPERTY(int thumbCount READ thumbCount NOTIFY thumbsChanged)
    Q_PROPERTY(int thumbReadyCount READ thumbReadyCount NOTIFY thumbsChanged)
    Q_PROPERTY(int thumbRevision READ thumbRevision NOTIFY thumbsChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString themeAccent READ themeAccent NOTIFY themeAccentChanged)
    Q_PROPERTY(QString themeAccentForeground READ themeAccentForeground NOTIFY themeAccentChanged)

public:
    explicit ShortcutBackend(QUrl source, double duration, QObject *parent = nullptr)
        : QObject(parent), m_source(std::move(source)), m_duration(duration) {}

    QUrl source() const { return m_source; }
    double duration() const { return m_duration; }
    int thumbCount() const { return 0; }
    int thumbReadyCount() const { return 0; }
    int thumbRevision() const { return 0; }
    bool busy() const { return false; }
    QString status() const { return {}; }
    QString themeAccent() const { return QStringLiteral("#FFD60A"); }
    QString themeAccentForeground() const { return QStringLiteral("black"); }

    Q_INVOKABLE bool load(const QUrl &) { return false; }
    Q_INVOKABLE void openVideoDialog() { ++openCount; }
    Q_INVOKABLE void exportDialog(double start, double end) {
        ++exportCount;
        lastStart = start;
        lastEnd = end;
    }
    Q_INVOKABLE QUrl suggestedExportUrl() const { return {}; }
    Q_INVOKABLE void exportClip(const QUrl &, double, double, int = 0) {}
    Q_INVOKABLE void requestThumbs(double start, double end) {
        ++thumbRequestCount;
        lastThumbStart = start;
        lastThumbEnd = end;
    }

    void announceInfo() { emit infoChanged(); }
    void announceExportDone() { emit exportDone(QStringLiteral("/tmp/exported.mp4")); }
    void announceExportNotice(const QString &message) { emit exportNotice(message); }

    int openCount = 0;
    int exportCount = 0;
    double lastStart = 0;
    double lastEnd = 0;
    int thumbRequestCount = 0;
    double lastThumbStart = 0;
    double lastThumbEnd = 0;

signals:
    void infoChanged();
    void thumbsChanged();
    void busyChanged();
    void statusChanged();
    void themeAccentChanged();
    void exportDone(const QString &path);
    void exportNotice(const QString &message);
    void exportFailed(const QString &message);
    void loadError(const QString &message);

private:
    QUrl m_source;
    double m_duration;
};

// Finds a DialogButton by its label ("primary" tells them apart from Labels).
static QQuickItem *dialogButton(QQuickWindow *window, const QString &text) {
    const auto items = window->findChildren<QQuickItem *>();
    for (QQuickItem *item : items) {
        if (item->property("primary").isValid() && item->property("text").toString() == text)
            return item;
    }
    return nullptr;
}

static QPoint itemCenter(QQuickItem *item) {
    return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
}

static QString mainQmlPath() {
    return QFileInfo(QString::fromUtf8(__FILE__)).dir().absoluteFilePath(
        QStringLiteral("../src/Main.qml"));
}

// A warning out of our QML used to scroll by while the suite read green — a
// Connections handler wired to a signal ShortcutBackend does not declare is
// exactly that, and it is how the stub drifting from Backend went unnoticed.
// Trapped warnings name their file, so only ones rooted in src/ count; Qt's
// own internals warn from qrc or .cpp paths and can never trip this.
static QtMessageHandler g_previousMessageHandler = nullptr;
static QMutex g_qmlWarningsMutex;
static QStringList g_qmlWarnings;

static void trapQmlWarnings(QtMsgType type, const QMessageLogContext &context,
                          const QString &message) {
    const QString file = QString::fromUtf8(context.file ? context.file : "");
    const bool ours = file.contains(QLatin1String("/src/"))
        && (file.endsWith(QLatin1String(".qml")) || file.endsWith(QLatin1String(".js")));
    if (ours && (type == QtWarningMsg || type == QtCriticalMsg)) {
        const QMutexLocker lock(&g_qmlWarningsMutex);
        g_qmlWarnings.append(file + QLatin1String(": ") + message);
    }
    if (g_previousMessageHandler)
        g_previousMessageHandler(type, context, message);
}

// Loads Main.qml against a stub backend and keeps the engine alive for as long
// as the window is in use, so each shortcut test is just the key presses.
class QmlHarness {
public:
    explicit QmlHarness(ShortcutBackend &backend) {
        m_engine.addImageProvider(QStringLiteral("thumbs"), new ThumbProvider);
        m_engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        m_engine.load(QUrl::fromLocalFile(mainQmlPath()));
        if (!m_engine.rootObjects().isEmpty())
            m_window = qobject_cast<QQuickWindow *>(m_engine.rootObjects().first());
    }

    QQuickWindow *window() const { return m_window; }
    QQmlApplicationEngine &engine() { return m_engine; }
    QQuickItem *trimBar() const {
        return m_window ? m_window->findChild<QQuickItem *>(QStringLiteral("trimBar")) : nullptr;
    }

private:
    QQmlApplicationEngine m_engine;
    QQuickWindow *m_window = nullptr;
};

class BackendTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanup();
    void cleanupTestCase();
    void openDialogDelegatesToFilePicker();
    void pickerSelectionLoadsVideo();
    void thumbnailSlotsAreExposedImmediately();
    void thumbProviderUsesRevisionPrefixedIds();
    void thumbProviderScalesHeightOnlyRequests();
    void thumbnailWorkerStopsBlockedJobs();
    void exportDialogDelegatesSuggestedUrlAndRange();
    void suggestedExportUrlAlwaysUsesMp4();
    void exportClipWritesMp4();
    void exportClipCanReplaceSourceFile();
    void exportZeroLengthClipFails();
    void exportRefusesRewrittenPathOverExistingFile();
    void exportStartFailureClearsBusy();
    void failedExportPreservesExistingFile();
    void qmlDoesNotCreateAudioOutputWithoutVideo();
    void qmlShortcutsTriggerBackendActions();
    void qmlArrowKeysMoveThePlayhead();
    void qmlSpaceChordsSetTheTrimEdges();
    void qmlZoomFocusesTheSelection();
    void qmlQuitConfirmsUnexportedTrim();
    void qmlExportNoticeShowsInTheStatusLine();
    void trimArgsReencodeForPreciseCuts();
    void trimArgsScaleTheShorterSide();
    void exportHeightsNeverUpscale();
    void exportClipNeverUpscalesWhenAskedDirectly();
    void exportClipCapsTheShorterSideInBothOrientations_data();
    void exportClipCapsTheShorterSideInBothOrientations();
    void exportOriginalCopiesStreamsAndKeepsTheFrameExactly();
    void exportFallsBackToReencodeWhenTheCopyWillNotMux();
    void copyPlanFollowsTheMeasuredList();
    void copyPlanJudgesEveryAudioTrack_data();
    void copyPlanJudgesEveryAudioTrack();
    void exportOriginalHonoursTheCopyPlan_data();
    void exportOriginalHonoursTheCopyPlan();
    void exportDurationHoldsOnBothPaths_data();
    void exportDurationHoldsOnBothPaths();
    void trimArgsRefuseAClipWithNoLength();
    void themeAccentReadsOmarchyColors();
    void themeAccentForegroundKeepsContrast();
#ifndef Q_OS_LINUX
    void nativeExportFiltersCarryTheQualityChoice();
#endif
#ifdef Q_OS_MACOS
    void toolPathSurvivesTheLaunchdPath();
#endif

private:
    QUrl videoUrl() const { return QUrl::fromLocalFile(m_videoPath); }
    QString formatName(const QString &path) const;
    void waitForBackgroundWork(Backend &backend);
    bool installBrokenFfmpeg(const QString &dirPath);
    QString makeVideo(const QString &name, int width, int height);

    QTemporaryDir m_dir;
    QString m_videoPath;
};

void BackendTests::initTestCase() {
    g_previousMessageHandler = qInstallMessageHandler(trapQmlWarnings);
    QQuickStyle::setStyle(QStringLiteral("Material"));

    QVERIFY2(m_dir.isValid(), "temporary directory is valid");
    m_videoPath = m_dir.filePath(QStringLiteral("clip.mp4"));

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    QVERIFY2(!ffmpeg.isEmpty(), "ffmpeg is available");

    QProcess proc;
    proc.start(ffmpeg, {
        QStringLiteral("-hide_banner"),
        QStringLiteral("-loglevel"),
        QStringLiteral("error"),
        QStringLiteral("-f"),
        QStringLiteral("lavfi"),
        QStringLiteral("-i"),
        QStringLiteral("testsrc=size=32x32:rate=1:duration=1"),
        QStringLiteral("-pix_fmt"),
        QStringLiteral("yuv420p"),
        QStringLiteral("-y"),
        m_videoPath,
    });
    QVERIFY2(proc.waitForFinished(10000), qPrintable(QString::fromUtf8(proc.readAll())));
    QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
    QCOMPARE(proc.exitCode(), 0);
    QVERIFY(QFileInfo::exists(m_videoPath));
}

// Fails the test that just ran if it produced a warning from our QML — the
// trap is only a gate if someone checks it, and this is the check.
void BackendTests::cleanup() {
    QStringList warnings;
    {
        const QMutexLocker lock(&g_qmlWarningsMutex);
        warnings.swap(g_qmlWarnings);
    }
    if (!warnings.isEmpty())
        QFAIL(qPrintable(warnings.join(QLatin1Char('\n'))));
}

void BackendTests::cleanupTestCase() {
    qInstallMessageHandler(g_previousMessageHandler);
}

QString BackendTests::makeVideo(const QString &name, int width, int height) {
    const QString path = m_dir.filePath(name);
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        return {};

    // 4:2:0 chroma cannot represent an odd side, and the odd sources are the
    // whole point of some of these fixtures.
    const bool odd = (width % 2) || (height % 2);
    const QString pixFmt = odd ? QStringLiteral("yuv444p") : QStringLiteral("yuv420p");

    QProcess proc;
    proc.start(ffmpeg, {
        QStringLiteral("-hide_banner"),
        QStringLiteral("-loglevel"), QStringLiteral("error"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"),
        QStringLiteral("testsrc=size=%1x%2:rate=1:duration=1").arg(width).arg(height),
        QStringLiteral("-pix_fmt"), pixFmt,
        QStringLiteral("-y"), path,
    });
    if (!proc.waitForFinished(20000) || proc.exitCode() != 0)
        return {};

    // Do not trust that asking produced it. testsrc keeps an odd size and
    // testsrc2 silently rounds it to even, so a fixture built with the wrong
    // generator tests nothing and looks green while doing it.
    const ffmpeg::VideoInfo made = ffmpeg::probe(path);
    if (!made.ok || made.width != width || made.height != height)
        return {};
    return path;
}

void BackendTests::waitForBackgroundWork(Backend &backend) {
    QTRY_VERIFY_WITH_TIMEOUT(backend.status().isEmpty(), 10000);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

QString BackendTests::formatName(const QString &path) const {
    const QString ffprobe = QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
    if (ffprobe.isEmpty())
        return {};

    QProcess proc;
    proc.start(ffprobe, {
        QStringLiteral("-v"),
        QStringLiteral("error"),
        QStringLiteral("-show_entries"),
        QStringLiteral("format=format_name"),
        QStringLiteral("-of"),
        QStringLiteral("default=noprint_wrappers=1:nokey=1"),
        path,
    });
    if (!proc.waitForFinished(10000))
        return {};
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)
        return {};
    return QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
}

// Drop an "ffmpeg" into dirPath that always fails to start (its shebang points
// nowhere), for tests that prepend dirPath to PATH.
bool BackendTests::installBrokenFfmpeg(const QString &dirPath) {
    QFile fake(QDir(dirPath).filePath(QStringLiteral("ffmpeg")));
    if (!fake.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    fake.write("#!/definitely/missing/omacut-ffmpeg\n");
    fake.close();
    return fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                               | QFileDevice::ExeOwner);
}

void BackendTests::openDialogDelegatesToFilePicker() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);

    backend.openVideoDialog();
    backend.openVideoDialog();

    QCOMPARE(picker->openCount, 2);
}

void BackendTests::pickerSelectionLoadsVideo() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy infoSpy(&backend, &Backend::infoChanged);

    emit picker->openSelected(videoUrl());

    QCOMPARE(infoSpy.count(), 1);
    QCOMPARE(backend.source(), videoUrl());
    QVERIFY(backend.duration() > 0);
    waitForBackgroundWork(backend);
}

void BackendTests::thumbnailSlotsAreExposedImmediately() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy thumbsSpy(&backend, &Backend::thumbsChanged);

    QVERIFY(backend.load(videoUrl()));

    QVERIFY(backend.thumbCount() > 0);
    QCOMPARE(backend.thumbReadyCount(), 0);
    waitForBackgroundWork(backend);
    QCOMPARE(backend.thumbReadyCount(), backend.thumbCount());
    QVERIFY(thumbsSpy.count() > 2);
}

void BackendTests::thumbProviderUsesRevisionPrefixedIds() {
    ThumbProvider provider;
    provider.setImages(QVector<QImage>(2));

    QImage image(2, 2, QImage::Format_RGB32);
    image.fill(Qt::red);
    provider.setImage(1, image);

    QSize size;
    QVERIFY(provider.requestImage(QStringLiteral("4/0"), &size, QSize()).isNull());
    QVERIFY(!provider.requestImage(QStringLiteral("4/1"), &size, QSize()).isNull());
    QCOMPARE(size, image.size());
}

void BackendTests::thumbProviderScalesHeightOnlyRequests() {
    ThumbProvider provider;
    provider.setImages(QVector<QImage>(1));

    QImage image(200, 100, QImage::Format_RGB32);
    image.fill(Qt::red);
    provider.setImage(0, image);

    QSize originalSize;
    const QImage scaled = provider.requestImage(QStringLiteral("1/0"), &originalSize, QSize(0, 50));

    QCOMPARE(originalSize, image.size());
    QCOMPARE(scaled.size(), QSize(100, 50));
}

void BackendTests::thumbnailWorkerStopsBlockedJobs() {
    const QString sleepBin = QStandardPaths::findExecutable(QStringLiteral("sleep"));
    QVERIFY2(!sleepBin.isEmpty(), "sleep is available");

    QTemporaryDir pathDir;
    QVERIFY(pathDir.isValid());
    const QString fakeFfmpeg = pathDir.filePath(QStringLiteral("ffmpeg"));
    QFile fake(fakeFfmpeg);
    QVERIFY(fake.open(QIODevice::WriteOnly | QIODevice::Truncate));
    fake.write(QStringLiteral("#!/bin/sh\nexec \"%1\" 30\n").arg(sleepBin).toUtf8());
    fake.close();
    QVERIFY(fake.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                | QFileDevice::ExeOwner));

    EnvVarGuard pathGuard("PATH");
    qputenv("PATH", QFile::encodeName(pathDir.path()));

    ThumbWorker worker(QStringLiteral("unused.mp4"), 0.0, 60.0, 4);
    worker.start();
    QTest::qWait(100);

    QElapsedTimer elapsed;
    elapsed.start();
    worker.requestStop();
    const bool stopped = worker.wait(2000);
    const qint64 elapsedMs = elapsed.elapsed();
    if (!stopped) {
        worker.terminate();
        worker.wait(2000);
    }

    QVERIFY2(stopped, qPrintable(QStringLiteral("worker did not stop within 2000 ms")));
    QVERIFY2(elapsedMs < 1500,
             qPrintable(QStringLiteral("worker stop took %1 ms").arg(elapsedMs)));
}

void BackendTests::exportDialogDelegatesSuggestedUrlAndRange() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);
    backend.exportDialog(0.25, 0.75);

    QCOMPARE(picker->exportCount, 1);
    QCOMPARE(picker->lastSuggestedUrl,
             QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("clip_trimmed.mp4"))));
    QCOMPARE(picker->lastStart, 0.25);
    QCOMPARE(picker->lastEnd, 0.75);
}

void BackendTests::suggestedExportUrlAlwaysUsesMp4() {
    const QString renamedSource = m_dir.filePath(QStringLiteral("renamed-source.webm"));
    QVERIFY(QFile::copy(m_videoPath, renamedSource));

    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);

    QVERIFY(backend.load(QUrl::fromLocalFile(renamedSource)));
    waitForBackgroundWork(backend);

    QCOMPARE(backend.suggestedExportUrl(),
             QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("renamed-source_trimmed.mp4"))));
}

void BackendTests::exportClipWritesMp4() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);
    QStringList statuses;
    connect(&backend, &Backend::statusChanged, [&backend, &statuses] {
        statuses << backend.status();
    });

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);

    const QString selectedPath = m_dir.filePath(QStringLiteral("actual-export.webm"));
    const QString mp4Path = m_dir.filePath(QStringLiteral("actual-export.mp4"));
    backend.exportClip(QUrl::fromLocalFile(selectedPath), 0.0, 1.0);

    QVERIFY(backend.busy());
    QCOMPARE(backend.status(), QStringLiteral("Exporting 0%"));
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 20000);

    QCOMPARE(failedSpy.count(), 0);

    // ffmpeg's -progress stream drove the status to a completed percentage.
    QVERIFY2(statuses.contains(QStringLiteral("Exporting 100%")),
             qPrintable(statuses.join(QStringLiteral(" | "))));
    QCOMPARE(doneSpy.count(), 1);
    QCOMPARE(doneSpy.first().at(0).toString(), mp4Path);
    QVERIFY(!backend.busy());
    QVERIFY(QFileInfo::exists(mp4Path));
    QVERIFY(!QFileInfo::exists(selectedPath));
    QVERIFY(ffmpeg::probe(mp4Path).ok);
    QVERIFY2(formatName(mp4Path).contains(QStringLiteral("mp4")),
             qPrintable(formatName(mp4Path)));
}

void BackendTests::exportClipCanReplaceSourceFile() {
    const QString sourcePath = m_dir.filePath(QStringLiteral("replace-source.mp4"));
    QVERIFY(QFile::copy(m_videoPath, sourcePath));

    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(QUrl::fromLocalFile(sourcePath)));
    waitForBackgroundWork(backend);

    backend.exportClip(QUrl::fromLocalFile(sourcePath), 0.0, 1.0);

    QVERIFY(backend.busy());
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 20000);

    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(doneSpy.count(), 1);
    QCOMPARE(doneSpy.first().at(0).toString(), sourcePath);
    QVERIFY(QFileInfo::exists(sourcePath));
    QVERIFY(ffmpeg::probe(sourcePath).ok);
    QVERIFY2(formatName(sourcePath).contains(QStringLiteral("mp4")),
             qPrintable(formatName(sourcePath)));
    QVERIFY(!QFileInfo::exists(sourcePath + QStringLiteral(".omacut-part.mp4")));
}

void BackendTests::exportZeroLengthClipFails() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);

    const QString outPath = m_dir.filePath(QStringLiteral("empty-range.mp4"));
    backend.exportClip(QUrl::fromLocalFile(outPath), 0.5, 0.5);

    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(doneSpy.count(), 0);
    QVERIFY(!backend.busy());
    QVERIFY(!QFileInfo::exists(outPath));
}

void BackendTests::exportRefusesRewrittenPathOverExistingFile() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);

    // The dialog confirmed "rewrite-target.webm"; forcing the .mp4 suffix
    // would land on this existing file the user was never asked about.
    const QString selectedPath = m_dir.filePath(QStringLiteral("rewrite-target.webm"));
    const QString mp4Path = m_dir.filePath(QStringLiteral("rewrite-target.mp4"));
    const QByteArray original("original contents");
    {
        QFile existing(mp4Path);
        QVERIFY(existing.open(QIODevice::WriteOnly | QIODevice::Truncate));
        existing.write(original);
        existing.close();
    }

    backend.exportClip(QUrl::fromLocalFile(selectedPath), 0.0, 1.0);

    QCOMPARE(failedSpy.count(), 1);
    QCOMPARE(doneSpy.count(), 0);
    QVERIFY(!backend.busy());

    QFile check(mp4Path);
    QVERIFY(check.open(QIODevice::ReadOnly));
    QCOMPARE(check.readAll(), original);
}

void BackendTests::exportStartFailureClearsBusy() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);

    QTemporaryDir pathDir;
    QVERIFY(pathDir.isValid());
    QVERIFY(installBrokenFfmpeg(pathDir.path()));

    EnvVarGuard pathGuard("PATH");
    qputenv("PATH", QFile::encodeName(pathDir.path()) + ':' + qgetenv("PATH"));

    backend.exportClip(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("failed.mp4"))),
                       0.0, 1.0);

    QVERIFY(backend.busy());
    QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);
    QVERIFY(!backend.busy());
    QVERIFY(backend.status().isEmpty());
    QVERIFY(!failedSpy.first().at(0).toString().isEmpty());
}

void BackendTests::failedExportPreservesExistingFile() {
    ThumbProvider provider;
    auto *picker = new FakeFilePicker;
    Backend backend(&provider, picker);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);

    // A pre-existing destination file that a failed export must not clobber.
    const QString outPath = m_dir.filePath(QStringLiteral("keep-me.mp4"));
    const QByteArray original("original contents");
    {
        QFile existing(outPath);
        QVERIFY(existing.open(QIODevice::WriteOnly | QIODevice::Truncate));
        existing.write(original);
        existing.close();
    }

    // Force ffmpeg to fail to start, the same way exportStartFailureClearsBusy does.
    QTemporaryDir pathDir;
    QVERIFY(pathDir.isValid());
    QVERIFY(installBrokenFfmpeg(pathDir.path()));

    EnvVarGuard pathGuard("PATH");
    qputenv("PATH", QFile::encodeName(pathDir.path()) + ':' + qgetenv("PATH"));

    backend.exportClip(QUrl::fromLocalFile(outPath), 0.0, 1.0);
    QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);

    // The original file survives untouched, and no temp part file is left behind.
    QFile check(outPath);
    QVERIFY(check.open(QIODevice::ReadOnly));
    QCOMPARE(check.readAll(), original);
    QVERIFY(!QFileInfo::exists(outPath + QStringLiteral(".omacut-part.mp4")));
}

void BackendTests::qmlDoesNotCreateAudioOutputWithoutVideo() {
    ShortcutBackend backend(QUrl(), 0.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QVERIFY(harness.window()->property("audioOutputReady").isValid());
    QCOMPARE(harness.window()->property("audioOutputReady").toBool(), false);
}

void BackendTests::qmlShortcutsTriggerBackendActions() {
    ShortcutBackend backend(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("shortcut-placeholder.mp4"))),
                            1.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QQuickWindow *window = harness.window();
    QTRY_VERIFY_WITH_TIMEOUT(window->property("audioOutputReady").toBool(), 3000);

    window->show();
    window->requestActivate();
    QTest::qWait(100);

    QTest::keyClick(window, Qt::Key_S, Qt::ControlModifier);
    QTRY_COMPARE_WITH_TIMEOUT(backend.exportCount, 1, 3000);

    QTest::keyClick(window, Qt::Key_O, Qt::ControlModifier);
    QTRY_COMPARE_WITH_TIMEOUT(backend.openCount, 1, 3000);

    // ? toggles the hotkey overlay, and Escape closes it again.
    QTest::keyClick(window, Qt::Key_Question);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("helpVisible").toBool(), true, 3000);
    QTest::keyClick(window, Qt::Key_Escape);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("helpVisible").toBool(), false, 3000);
    QCOMPARE(backend.openCount, 1);
}

void BackendTests::qmlArrowKeysMoveThePlayhead() {
    ShortcutBackend backend(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("shortcut-placeholder.mp4"))),
                            20.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QQuickWindow *window = harness.window();
    QTRY_VERIFY_WITH_TIMEOUT(window->property("audioOutputReady").toBool(), 3000);

    // The trim only spans the video once the backend reports what it loaded.
    backend.announceInfo();
    QQuickItem *trimBar = harness.trimBar();
    QVERIFY(trimBar);
    QCOMPARE(trimBar->property("endSec").toDouble(), 20.0);

    window->show();
    window->requestActivate();
    QTest::qWait(100);

    QTest::keyClick(window, Qt::Key_Right);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 1.0, 3000);

    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 6.0, 3000);

    QTest::keyClick(window, Qt::Key_Right, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 6.2, 3000);

    QTest::keyClick(window, Qt::Key_Left, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 6.0, 3000);

    QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 1.0, 3000);

    // Seeking never leaves the trim, so this stops at the start instead of -4.
    QTest::keyClick(window, Qt::Key_Left);
    QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 0.0, 3000);

    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("startSec").toDouble(), 5.0, 3000);
    QCOMPARE(trimBar->property("endSec").toDouble(), 20.0);
}

void BackendTests::qmlSpaceChordsSetTheTrimEdges() {
    ShortcutBackend backend(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("shortcut-placeholder.mp4"))),
                            20.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QQuickWindow *window = harness.window();
    QTRY_VERIFY_WITH_TIMEOUT(window->property("audioOutputReady").toBool(), 3000);

    backend.announceInfo();
    QQuickItem *trimBar = harness.trimBar();
    QVERIFY(trimBar);

    window->show();
    window->requestActivate();
    QTest::qWait(100);

    // Park the playhead at 15 s and pull the end in to it.
    for (int i = 0; i < 3; ++i)
        QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 15.0, 3000);
    QTest::keyClick(window, Qt::Key_Space, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("endSec").toDouble(), 15.0, 3000);

    // Same for the start, at 5 s.
    QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("playheadSec").toDouble(), 5.0, 3000);
    QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("startSec").toDouble(), 5.0, 3000);

    // The edges never cross: pulling the end onto the start stops 0.1 s past it.
    QTest::keyClick(window, Qt::Key_Space, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("endSec").toDouble(), 5.1, 3000);
    QCOMPARE(trimBar->property("startSec").toDouble(), 5.0);
}

void BackendTests::qmlZoomFocusesTheSelection() {
    ShortcutBackend backend(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("shortcut-placeholder.mp4"))),
                            20.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QQuickWindow *window = harness.window();
    QTRY_VERIFY_WITH_TIMEOUT(window->property("audioOutputReady").toBool(), 3000);

    backend.announceInfo();
    QQuickItem *trimBar = harness.trimBar();
    QVERIFY(trimBar);

    window->show();
    window->requestActivate();
    QTest::qWait(100);

    // Trim to 5..15, then zoom: the selection fills 80% of the track, so the
    // window stretches an extra eighth of the selection on each side.
    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("startSec").toDouble(), 5.0, 3000);
    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Space, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("endSec").toDouble(), 15.0, 3000);

    QTest::keyClick(window, Qt::Key_Z);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("zoomed").toBool(), true, 3000);
    QCOMPARE(trimBar->property("viewStartSec").toDouble(), 3.75);
    QCOMPARE(trimBar->property("viewEndSec").toDouble(), 16.25);

    // The filmstrip regenerates for the window, so the thumbs match the zoom.
    QCOMPARE(backend.thumbRequestCount, 1);
    QCOMPARE(backend.lastThumbStart, 3.75);
    QCOMPARE(backend.lastThumbEnd, 16.25);

    // Tighten the trim while zoomed: end to the playhead at 10 s.
    QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Space, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("endSec").toDouble(), 10.0, 3000);

    // The selection changed since the zoom, so Z zooms again instead of out.
    QTest::keyClick(window, Qt::Key_Z);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("viewStartSec").toDouble(), 4.375, 3000);
    QCOMPARE(trimBar->property("viewEndSec").toDouble(), 10.625);
    QCOMPARE(trimBar->property("zoomed").toBool(), true);
    QCOMPARE(backend.thumbRequestCount, 2);

    // Untouched since the last zoom, so Z now zooms back out to the whole video.
    QTest::keyClick(window, Qt::Key_Z);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("zoomed").toBool(), false, 3000);
    QCOMPARE(backend.thumbRequestCount, 3);
    QCOMPARE(backend.lastThumbStart, 0.0);
    QCOMPARE(backend.lastThumbEnd, 20.0);
}

void BackendTests::qmlQuitConfirmsUnexportedTrim() {
    ShortcutBackend backend(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("shortcut-placeholder.mp4"))),
                            20.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QQuickWindow *window = harness.window();
    QTRY_VERIFY_WITH_TIMEOUT(window->property("audioOutputReady").toBool(), 3000);

    backend.announceInfo();
    QQuickItem *trimBar = harness.trimBar();
    QVERIFY(trimBar);

    window->show();
    window->requestActivate();
    QTest::qWait(100);

    // Trim the video, making the work unexported: Q now asks instead of quitting.
    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Space, Qt::ControlModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("startSec").toDouble(), 5.0, 3000);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("trimDirty").toBool(), true, 3000);

    QTest::keyClick(window, Qt::Key_Q);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), true, 3000);

    // Escape backs out of the confirmation.
    QTest::keyClick(window, Qt::Key_Escape);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), false, 3000);

    // The dialog is keyboard-driven: arrows move between the buttons instead
    // of seeking, and Enter presses the focused one. Right from the default
    // Export focus wraps around to Cancel, which closes without exporting.
    QTest::keyClick(window, Qt::Key_Q);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), true, 3000);
    QTest::keyClick(window, Qt::Key_Right);
    QTest::keyClick(window, Qt::Key_Return);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), false, 3000);
    QCOMPARE(backend.exportCount, 0);
    QCOMPARE(trimBar->property("playheadSec").toDouble(), 5.0);

    // Enter on the default Export focus exports, as does Ctrl+S.
    QTest::keyClick(window, Qt::Key_Q);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), true, 3000);
    QTest::keyClick(window, Qt::Key_Return);
    QTRY_COMPARE_WITH_TIMEOUT(backend.exportCount, 1, 3000);
    QCOMPARE(window->property("quitConfirmVisible").toBool(), false);

    // The buttons work with the mouse too: Cancel dismisses, Export exports.
    QTest::keyClick(window, Qt::Key_Q);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), true, 3000);
    QQuickItem *cancelButton = dialogButton(window, QStringLiteral("Cancel"));
    QVERIFY(cancelButton);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, itemCenter(cancelButton));
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), false, 3000);
    QCOMPARE(backend.exportCount, 1);

    QTest::keyClick(window, Qt::Key_Q);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), true, 3000);
    QQuickItem *exportButton = dialogButton(window, QStringLiteral("Export"));
    QVERIFY(exportButton);
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, itemCenter(exportButton));
    QTRY_COMPARE_WITH_TIMEOUT(backend.exportCount, 2, 3000);
    QCOMPARE(window->property("quitConfirmVisible").toBool(), false);

    // A completed export cleans the trim; changing it again re-dirties.
    backend.announceExportDone();
    QTRY_COMPARE_WITH_TIMEOUT(window->property("trimDirty").toBool(), false, 3000);
    QTest::keyClick(window, Qt::Key_Right, Qt::ShiftModifier);
    QTest::keyClick(window, Qt::Key_Space, Qt::AltModifier);
    QTRY_COMPARE_WITH_TIMEOUT(trimBar->property("endSec").toDouble(), 10.0, 3000);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("trimDirty").toBool(), true, 3000);

    // Confirming the quit really ends the app: the window closes instead of
    // being re-intercepted by onClosing, and Qt.quit() is requested too.
    QSignalSpy quitSpy(&harness.engine(), &QQmlApplicationEngine::quit);
    QTest::keyClick(window, Qt::Key_Q);
    QTRY_COMPARE_WITH_TIMEOUT(window->property("quitConfirmVisible").toBool(), true, 3000);
    QTest::keyClick(window, Qt::Key_Left);
    QTest::keyClick(window, Qt::Key_Return);
    QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(), 3000);
    QCOMPARE(quitSpy.count(), 1);
}

// exportNotice is how a successful export that took a different path than
// asked (a stream copy that had to be re-encoded) reaches the UI. The stub
// used to lack the signal, so the onExportNotice handler silently never ran
// while the suite stayed green — this emits through the stub and reads back
// what the status line actually renders.
void BackendTests::qmlExportNoticeShowsInTheStatusLine() {
    ShortcutBackend backend(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("notice-placeholder.mp4"))),
                            20.0);
    QmlHarness harness(backend);

    QVERIFY2(harness.window(), qPrintable(mainQmlPath()));
    QQuickWindow *window = harness.window();
    QTRY_VERIFY_WITH_TIMEOUT(window->property("audioOutputReady").toBool(), 3000);

    const QString message = QStringLiteral("Copied streams would not mux; re-encoded");
    backend.announceExportNotice(message);

    QTRY_COMPARE_WITH_TIMEOUT(window->property("noticeText").toString(), message, 3000);
    QCOMPARE(window->property("statusText").toString(), message);
}

void BackendTests::trimArgsReencodeForPreciseCuts() {
    // "Original" asks for a length cut and nothing else, so it copies the
    // streams rather than re-encoding them. Nothing is decoded, so nothing can
    // be lost and no encoder can refuse the frame size.
    const QStringList original = ffmpeg::trimArgs(QStringLiteral("in.mp4"),
                                                  QStringLiteral("out.mp4"),
                                                  0.25, 0.75, 0, {true, true});
    QVERIFY(original.contains(QStringLiteral("copy")));
    QVERIFY(!original.contains(QStringLiteral("libx264")));
    QVERIFY(original.contains(QStringLiteral("+faststart")));

    // Asking for a size is asking for a re-encode; there is no other way to
    // change the frame.
    const QStringList scaled = ffmpeg::trimArgs(QStringLiteral("in.mp4"),
                                                QStringLiteral("out.mp4"),
                                                0.25, 0.75, 720);
    QVERIFY(scaled.contains(QStringLiteral("libx264")));
    QVERIFY(scaled.contains(QStringLiteral("aac")));
    // Not cosmetic. libx264 keeps whatever chroma the source decoded to, and
    // AVFoundation will not open High 4:4:4 Predictive: a VP9 source re-encoded
    // without this came out as h264 + aac and QuickTime still refused it.
    const int pixAt = scaled.indexOf(QStringLiteral("-pix_fmt"));
    QVERIFY(pixAt >= 0);
    QCOMPARE(scaled.value(pixAt + 1), QStringLiteral("yuv420p"));
    QVERIFY(scaled.contains(QStringLiteral("+faststart")));
    QVERIFY(!scaled.contains(QStringLiteral("copy")));

    // Progress reporting goes to stdout so the UI can show a percentage, on
    // both paths.
    for (const QStringList &args : {original, scaled}) {
        const int progressAt = args.indexOf(QStringLiteral("-progress"));
        QVERIFY(progressAt >= 0);
        QCOMPARE(args.value(progressAt + 1), QStringLiteral("pipe:1"));
    }
}

void BackendTests::trimArgsScaleTheShorterSide() {
    // No scale request, no scale filter.
    QVERIFY(!ffmpeg::trimArgs(QStringLiteral("in.mp4"), QStringLiteral("out.mp4"), 0.0, 1.0)
                 .contains(QStringLiteral("-vf")));

    // The filter caps whichever side is shorter, keeping the aspect ratio for
    // portrait and landscape alike.
    const QStringList args = ffmpeg::trimArgs(QStringLiteral("in.mp4"), QStringLiteral("out.mp4"),
                                              0.0, 1.0, 1080);
    const int vfAt = args.indexOf(QStringLiteral("-vf"));
    QVERIFY(vfAt >= 0);
    // The cap is min(asked, shorter side) rather than the asked height, which is
    // what stops it upscaling for a caller that never consulted exportHeights.
    // Both sides are floored to even, and to at least 2: libx264 refuses an odd
    // frame outright, and on a tiny source the rounding can otherwise reach zero.
    QCOMPARE(args.value(vfAt + 1),
             QStringLiteral("scale='max(2,2*floor(iw*min(1080,min(iw,ih))/min(iw,ih)/2))'"
                            ":'max(2,2*floor(ih*min(1080,min(iw,ih))/min(iw,ih)/2))'"));
}

void BackendTests::exportHeightsNeverUpscale() {
    QCOMPARE(Backend::exportHeights(3840, 2160), (QList<int>{1080, 720}));
    // Portrait sources are judged by their shorter side too.
    QCOMPARE(Backend::exportHeights(2160, 3840), (QList<int>{1080, 720}));
    QCOMPARE(Backend::exportHeights(1920, 1080), (QList<int>{720}));
    // At or below a target there's nothing to gain, so it isn't offered.
    QCOMPARE(Backend::exportHeights(1280, 720), QList<int>{});
    QCOMPARE(Backend::exportHeights(0, 0), QList<int>{});
}

void BackendTests::themeAccentReadsOmarchyColors() {
    const QString fallback = QStringLiteral("#FFD60A");
    const QString colorsPath = m_dir.filePath(QStringLiteral("colors.toml"));

    // No file at all — the non-omarchy case — keeps the fallback.
    QCOMPARE(Backend::accentFromColorsFile(m_dir.filePath(QStringLiteral("missing.toml")), fallback),
             fallback);

    const auto writeColors = [&colorsPath](const char *contents) {
        QFile file(colorsPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(contents);
    };

    writeColors("# omarchy theme\n"
                "mode = \"dark\"\n"
                "background = \"#121212\"\n"
                "accent = \"#33ccff\"\n");
    QCOMPARE(Backend::accentFromColorsFile(colorsPath, fallback), QStringLiteral("#33ccff"));

    writeColors("accent = '#aabbcc'\n");
    QCOMPARE(Backend::accentFromColorsFile(colorsPath, fallback), QStringLiteral("#aabbcc"));

    // A value that isn't a color keeps the fallback rather than breaking bindings.
    writeColors("accent = \"not-a-color\"\n");
    QCOMPARE(Backend::accentFromColorsFile(colorsPath, fallback), fallback);

    // As does a theme without an accent at all.
    writeColors("background = \"#121212\"\n");
    QCOMPARE(Backend::accentFromColorsFile(colorsPath, fallback), fallback);
}

void BackendTests::themeAccentForegroundKeepsContrast() {
    QCOMPARE(Backend::foregroundFor(QStringLiteral("#FFD60A")), QStringLiteral("black"));
    QCOMPARE(Backend::foregroundFor(QStringLiteral("#222266")), QStringLiteral("white"));
    QCOMPARE(Backend::foregroundFor(QStringLiteral("garbage")), QStringLiteral("black"));
}

#ifndef Q_OS_LINUX
// The portal picker gets a real "Quality" combo; the native one has to smuggle
// the same choice through the save panel's file-format popup. What matters is
// that every offer round-trips back to the scale height Backend expects.
void BackendTests::nativeExportFiltersCarryTheQualityChoice() {
    const QStringList none = NativeFilePicker::exportNameFilters({});
    QCOMPARE(none.size(), 1);
    QCOMPARE(NativeFilePicker::scaleHeightForFilter(none.first()), 0);

    const QStringList offers = NativeFilePicker::exportNameFilters({1080, 720});
    QCOMPARE(offers.size(), 3);
    // Original stays first, so the default selection never downscales.
    QCOMPARE(NativeFilePicker::scaleHeightForFilter(offers.at(0)), 0);
    QCOMPARE(NativeFilePicker::scaleHeightForFilter(offers.at(1)), 1080);
    QCOMPARE(NativeFilePicker::scaleHeightForFilter(offers.at(2)), 720);

    // The container is fixed no matter which quality is picked.
    for (const QString &offer : offers)
        QVERIFY2(offer.contains(QStringLiteral("(*.mp4)")), qPrintable(offer));

    // Anything unrecognised means "don't downscale", the same answer the portal
    // picker gives when no choice comes back at all.
    QCOMPARE(NativeFilePicker::scaleHeightForFilter(QStringLiteral("Whatever (*.mp4)")), 0);
    QCOMPARE(NativeFilePicker::scaleHeightForFilter(QString()), 0);
}
#endif

#ifdef Q_OS_MACOS
// A .app launched from Finder gets launchd's PATH, which has no Homebrew in it.
// Bare findExecutable() therefore fails and the app reports "ffprobe was not
// found" on a machine where ffprobe plainly works — so toolPath() has to look
// past PATH. The first check is the falsifier: if the stripped PATH could still
// find ffprobe, the second check would prove nothing.
void BackendTests::toolPathSurvivesTheLaunchdPath() {
    EnvVarGuard pathGuard("PATH");
    qputenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin");

    if (!QStandardPaths::findExecutable(QStringLiteral("ffprobe")).isEmpty())
        QSKIP("ffprobe is on the launchd PATH here, so there is nothing to fall back from.");

    const QString found = ffmpeg::toolPath(QStringLiteral("ffprobe"));
    if (found.isEmpty())
        QSKIP("ffprobe is installed somewhere this fallback does not know about.");
    QVERIFY(QFileInfo(found).isExecutable());

    // And a tool that really is missing still comes back empty rather than
    // some half-path the callers would try to run.
    QVERIFY(ffmpeg::toolPath(QStringLiteral("omacut-no-such-tool")).isEmpty());
}
#endif

// exportHeightsNeverUpscale covers the list the export dialog OFFERS. That is
// not the same as what exportClip ACCEPTS, and the difference is a real bug that
// an independent verifier hit: calling exportClip directly with 1080 on a 720p
// source walked straight past the offer list and blew the frame up. So this test
// takes that route deliberately - no dialog, no exportHeights - and reads the
// dimensions back off the file.
//
// The second half is the positive control. Without it, a build where scaling had
// stopped working altogether would pass the "never upscales" half perfectly.
void BackendTests::exportClipNeverUpscalesWhenAskedDirectly() {
    ThumbProvider provider;
    Backend backend(&provider, new FakeFilePicker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(videoUrl()));
    waitForBackgroundWork(backend);

    // The fixture is 32x32, so 720 is an upscale by any reading.
    const QString upPath = m_dir.filePath(QStringLiteral("upscale-attempt.mp4"));
    backend.exportClip(QUrl::fromLocalFile(upPath), 0.0, 1.0, 720);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 20000);
    QCOMPARE(failedSpy.count(), 0);
    QVERIFY(QFileInfo::exists(upPath));

    const ffmpeg::VideoInfo upInfo = ffmpeg::probe(upPath);
    QVERIFY2(upInfo.ok, qPrintable(upInfo.error));
    QCOMPARE(upInfo.width, 32);
    QCOMPARE(upInfo.height, 32);

    doneSpy.clear();
    failedSpy.clear();

    // ...and a genuine downscale still downscales.
    const QString downPath = m_dir.filePath(QStringLiteral("downscale.mp4"));
    backend.exportClip(QUrl::fromLocalFile(downPath), 0.0, 1.0, 16);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 20000);
    QCOMPARE(failedSpy.count(), 0);

    const ffmpeg::VideoInfo downInfo = ffmpeg::probe(downPath);
    QVERIFY2(downInfo.ok, qPrintable(downInfo.error));
    QCOMPARE(downInfo.width, 16);
    QCOMPARE(downInfo.height, 16);
}

// The scale filter has two branches, picked by gt(iw,ih): landscape caps the
// height and leaves the width free, portrait caps the width and leaves the
// height free. The 32x32 fixture takes the portrait branch for both, so on its
// own it locks half the expression - an edit to the landscape side would not go
// red. Both orientations, both directions, so nothing here is untested.
//
// This was worth doing because a reviewer read the expression as capping HEIGHT
// unconditionally and expected a 720x1280 clip asked for 1080p to come back
// around 405x720. It comes back 720x1280. The premise was wrong, but nothing in
// the suite said so, and Marcin shoots vertical on a phone.
void BackendTests::exportClipCapsTheShorterSideInBothOrientations_data() {
    QTest::addColumn<int>("srcW");
    QTest::addColumn<int>("srcH");
    QTest::addColumn<int>("asked");
    QTest::addColumn<int>("wantW");
    QTest::addColumn<int>("wantH");

    // Landscape and portrait, above the shorter side (must not change) and
    // below it (must scale, transposed). The fixture every other test uses is
    // square, so gt(iw,ih) is always false there and only one branch of the
    // filter was ever exercised - swapping the two branches used to pass the
    // whole suite.
    QTest::addRow("landscape 64x32 asked 48") << 64 << 32 << 48 << 64 << 32;
    QTest::addRow("landscape 64x32 asked 16") << 64 << 32 << 16 << 32 << 16;
    QTest::addRow("portrait 32x64 asked 48") << 32 << 64 << 48 << 32 << 64;
    QTest::addRow("portrait 32x64 asked 16") << 32 << 64 << 16 << 16 << 32;

    // Odd sources come back EVEN on this path, never odd and never rounded up.
    // libx264 refuses an odd frame when the output lands in 4:2:0 - a 1280x719
    // source asked for 720p exited 187 and wrote no file - and rounding up
    // would be an upscale for a request that asked for less. Preserving an odd
    // frame exactly is Original's job, and Original copies the streams instead
    // of coming through here.
    QTest::addRow("odd square 33x33 asked 720") << 33 << 33 << 720 << 32 << 32;
    QTest::addRow("odd landscape 65x33 asked 720") << 65 << 33 << 720 << 64 << 32;
    QTest::addRow("odd portrait 33x65 asked 720") << 33 << 65 << 720 << 32 << 64;
    QTest::addRow("odd landscape 65x33 asked 16") << 65 << 33 << 16 << 30 << 16;

    // Smaller than any quality the dialog would ever offer.
    QTest::addRow("tiny 16x10 asked 720") << 16 << 10 << 720 << 16 << 10;

    // The min() boundary: asked for exactly the shorter side. Round 1's
    // "correctly did not upscale" evidence was this input, and it passed while
    // proving nothing, so it is pinned deliberately rather than hit by luck.
    QTest::addRow("boundary even 64x32 asked 32") << 64 << 32 << 32 << 64 << 32;
    QTest::addRow("boundary odd 65x33 asked 33") << 65 << 33 << 33 << 64 << 32;

    // The pair an independent verifier reported, one pixel apart and with
    // completely different outcomes. The second is the file libx264 refused.
    QTest::addRow("odd short side 1280x721 asked 720") << 1280 << 721 << 720 << 1278 << 720;
    QTest::addRow("odd short side 1280x719 asked 720") << 1280 << 719 << 720 << 1280 << 718;
}

// One row per shape, so a failure names the shape that failed and does not hide
// the rows behind it, and adding a shape is one addRow rather than another
// branch in a loop.
void BackendTests::exportClipCapsTheShorterSideInBothOrientations() {
    QFETCH(int, srcW);
    QFETCH(int, srcH);
    QFETCH(int, asked);
    QFETCH(int, wantW);
    QFETCH(int, wantH);

    const QString src = makeVideo(QStringLiteral("src-%1x%2.mp4").arg(srcW).arg(srcH), srcW, srcH);
    QVERIFY2(!src.isEmpty(), "fixture could not be built at the size asked for");

    // Assert what was actually produced, not what was requested. testsrc keeps
    // an odd size and testsrc2 silently rounds it, so a generator swap would
    // otherwise leave every odd-dimension row green while testing nothing.
    const ffmpeg::VideoInfo srcInfo = ffmpeg::probe(src);
    QVERIFY2(srcInfo.ok, qPrintable(srcInfo.error));
    QCOMPARE(srcInfo.width, srcW);
    QCOMPARE(srcInfo.height, srcH);

    ThumbProvider provider;
    Backend backend(&provider, new FakeFilePicker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(QUrl::fromLocalFile(src)));
    waitForBackgroundWork(backend);

    const QString out = m_dir.filePath(QStringLiteral("capped-%1x%2-%3.mp4")
                                           .arg(srcW).arg(srcH).arg(asked));
    backend.exportClip(QUrl::fromLocalFile(out), 0.0, 1.0, asked);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 30000);
    QVERIFY(failedSpy.isEmpty());

    const ffmpeg::VideoInfo info = ffmpeg::probe(out);
    QVERIFY2(info.ok, qPrintable(info.error));
    QCOMPARE(info.width, wantW);
    QCOMPARE(info.height, wantH);
}

// Original is a length cut and nothing else. It copies the streams, so the frame
// comes out byte-identical in size and codec - including the odd frame sizes that
// no encoder will accept, which is what makes this the path that cannot fail on
// dimensions.
void BackendTests::exportOriginalCopiesStreamsAndKeepsTheFrameExactly() {
    const QString src = makeVideo(QStringLiteral("copy-odd.mp4"), 33, 33);
    QVERIFY(!src.isEmpty());

    ThumbProvider provider;
    Backend backend(&provider, new FakeFilePicker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);

    QVERIFY(backend.load(QUrl::fromLocalFile(src)));
    waitForBackgroundWork(backend);

    const QString out = m_dir.filePath(QStringLiteral("copy-odd-out.mp4"));
    backend.exportClip(QUrl::fromLocalFile(out), 0.0, 1.0);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 20000);
    QVERIFY(failedSpy.isEmpty());

    const ffmpeg::VideoInfo info = ffmpeg::probe(out);
    QVERIFY2(info.ok, qPrintable(info.error));
    // 33x33 is a frame libx264 refuses. Copying it through is the whole point.
    QCOMPARE(info.width, 33);
    QCOMPARE(info.height, 33);
}

// A stream copy is only possible if the MP4 muxer will carry the source codec.
// FLV1 is one it will not: "Could not find tag for codec flv1". Refusing the
// export there would be a step backwards from re-encoding everything, so the
// copy failure has to fall back rather than surface. The user asked for a clip.
void BackendTests::exportFallsBackToReencodeWhenTheCopyWillNotMux() {
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    QVERIFY(!ffmpeg.isEmpty());
    const QString src = m_dir.filePath(QStringLiteral("flv1.flv"));
    QProcess make;
    make.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"),
                        QStringLiteral("error"), QStringLiteral("-f"), QStringLiteral("lavfi"),
                        QStringLiteral("-i"),
                        QStringLiteral("testsrc=size=64x48:rate=10:duration=2"),
                        QStringLiteral("-c:v"), QStringLiteral("flv"),
                        QStringLiteral("-y"), src});
    QVERIFY(make.waitForFinished(20000));
    if (make.exitCode() != 0)
        QSKIP("this ffmpeg cannot write FLV1, so there is nothing to refuse");

    ThumbProvider provider;
    Backend backend(&provider, new FakeFilePicker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);
    QSignalSpy noticeSpy(&backend, &Backend::exportNotice);

    QVERIFY(backend.load(QUrl::fromLocalFile(src)));
    waitForBackgroundWork(backend);

    const QString out = m_dir.filePath(QStringLiteral("flv1-out.mp4"));
    backend.exportClip(QUrl::fromLocalFile(out), 0.0, 1.0);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 30000);

    QVERIFY2(failedSpy.isEmpty(), "a codec MP4 will not carry must not fail the export");
    QCOMPARE(doneSpy.count(), 1);
    // FLV1 is not on the copy list, so this never attempts a copy at all: it is
    // re-encoded from the start and there is nothing to announce. The notice is
    // for the other case, where a copy was tried and the muxer refused it.
    QCOMPARE(noticeSpy.count(), 0);

    const ffmpeg::VideoInfo info = ffmpeg::probe(out);
    QVERIFY2(info.ok, qPrintable(info.error));
    QCOMPARE(formatName(out), QStringLiteral("mov,mp4,m4a,3gp,3g2,mj2"));
    QVERIFY(!backend.busy());

    // The positive control: a source that CAN be copied is still copied, so the
    // fallback has not quietly become the only path.
    QSignalSpy copyNotice(&backend, &Backend::exportNotice);
    const QString copyable = makeVideo(QStringLiteral("copyable.mp4"), 64, 48);
    QVERIFY(!copyable.isEmpty());
    QVERIFY(backend.load(QUrl::fromLocalFile(copyable)));
    waitForBackgroundWork(backend);
    doneSpy.clear();
    backend.exportClip(QUrl::fromLocalFile(m_dir.filePath(QStringLiteral("copyable-out.mp4"))),
                       0.0, 1.0);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 30000);
    QVERIFY(failedSpy.isEmpty());
    QCOMPARE(copyNotice.count(), 0);
}

// The list is measurement, not opinion. Anything not measured is re-encoded,
// including codecs that obviously "should" work - HEVC and ProRes are absent on
// purpose, and this test is where someone will notice if they add one without a
// fixture to back it.
void BackendTests::copyPlanFollowsTheMeasuredList() {
    const auto plan = [](const char *v, const QStringList &a) {
        ffmpeg::VideoInfo info;
        info.videoCodec = QString::fromUtf8(v);
        info.audioCodecs = a;
        return ffmpeg::copyPlanFor(info);
    };

    QVERIFY(plan("h264", {"aac"}).video);
    QVERIFY(plan("h264", {"aac"}).audio);
    QVERIFY(plan("mpeg4", {"aac"}).video);
    QVERIFY(plan("mjpeg", {"aac"}).video);

    // Per stream: H.264 video is fine, MP3 audio is not, and the file gets to
    // keep its video untouched either way.
    QVERIFY(plan("h264", {"mp3"}).video);
    QVERIFY(!plan("h264", {"mp3"}).audio);

    // AVFoundation will not open VP9 in an MP4 at all.
    QVERIFY(!plan("vp9", {"opus"}).video);
    QVERIFY(!plan("vp9", {"opus"}).audio);

    // Unmeasured means re-encode, however plausible it looks.
    QVERIFY(!plan("hevc", {"aac"}).video);
    QVERIFY(!plan("prores", {"pcm_s16le"}).video);

    // A file with no audio has no reason to force a re-encode.
    QVERIFY(plan("h264", {}).audio);
}

// The export maps EVERY audio stream and settles them with one -c:a, so the
// audio verdict is only as good as the worst track. Judging the first and
// applying it to all is the bug this table exists against: an aac in front of
// an mp3 copied BOTH through, and the mp3 landed in the MP4 where a Mac cannot
// hear it.
void BackendTests::copyPlanJudgesEveryAudioTrack_data() {
    QTest::addColumn<QString>("videoCodec");
    QTest::addColumn<QStringList>("audioCodecs");
    QTest::addColumn<bool>("wantVideo");
    QTest::addColumn<bool>("wantAudio");

    QTest::addRow("aac only") << QStringLiteral("h264") << QStringList{"aac"}
                              << true << true;
    QTest::addRow("aac + aac") << QStringLiteral("h264") << QStringList{"aac", "aac"}
                               << true << true;
    QTest::addRow("aac + mp3") << QStringLiteral("h264") << QStringList{"aac", "mp3"}
                               << true << false;
    QTest::addRow("mp3 + aac") << QStringLiteral("h264") << QStringList{"mp3", "aac"}
                               << true << false;
    QTest::addRow("mp3 only") << QStringLiteral("h264") << QStringList{"mp3"}
                              << true << false;

    // Video keeps its own verdict either way: a copyable codec still copies
    // while the audio re-encodes, an unmeasured one re-encodes alongside it.
    QTest::addRow("mjpeg + aac + mp3") << QStringLiteral("mjpeg")
                                       << QStringList{"aac", "mp3"} << true << false;
    QTest::addRow("vp9 + aac + mp3") << QStringLiteral("vp9")
                                     << QStringList{"aac", "mp3"} << false << false;
}

void BackendTests::copyPlanJudgesEveryAudioTrack() {
    QFETCH(QString, videoCodec);
    QFETCH(QStringList, audioCodecs);
    QFETCH(bool, wantVideo);
    QFETCH(bool, wantAudio);

    ffmpeg::VideoInfo info;
    info.videoCodec = videoCodec;
    info.audioCodecs = audioCodecs;
    const ffmpeg::CopyPlan plan = ffmpeg::copyPlanFor(info);
    QCOMPARE(plan.video, wantVideo);
    QCOMPARE(plan.audio, wantAudio);
}

void BackendTests::exportOriginalHonoursTheCopyPlan_data() {
    QTest::addColumn<QStringList>("encodeArgs");
    QTest::addColumn<QString>("suffix");
    QTest::addColumn<QString>("wantVideo");
    QTest::addColumn<QStringList>("wantAudios");

    QTest::addRow("h264 + aac stays as it is")
        << QStringList{"-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac"}
        << QStringLiteral("mp4") << QStringLiteral("h264") << QStringList{"aac"};
    // Video copied, audio rebuilt: the MP3 track survives muxing and then does
    // not exist as far as a Mac is concerned.
    QTest::addRow("h264 + mp3 keeps video, re-encodes audio")
        << QStringList{"-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "libmp3lame"}
        << QStringLiteral("mkv") << QStringLiteral("h264") << QStringList{"aac"};
    // Neither stream is playable in an MP4, so both are rebuilt.
    QTest::addRow("vp9 + opus is re-encoded whole")
        << QStringList{"-c:v", "libvpx-vp9", "-b:v", "200k", "-c:a", "libopus"}
        << QStringLiteral("webm") << QStringLiteral("h264") << QStringList{"aac"};
    // Two audio tracks, only the first copyable - the same sine mapped twice
    // with per-stream codecs. Judged on the aac alone this used to copy BOTH
    // through and the mp3 sat in the MP4 unheard; the right answer keeps both
    // tracks and rebuilds the mp3 as aac.
    QTest::addRow("h264 + aac + mp3 keeps both, re-encodes audio")
        << QStringList{"-map", "0:v", "-map", "1:a", "-map", "1:a",
                       "-c:v", "libx264", "-pix_fmt", "yuv420p",
                       "-c:a:0", "aac", "-c:a:1", "libmp3lame"}
        << QStringLiteral("mkv") << QStringLiteral("h264") << QStringList{"aac", "aac"};
}

void BackendTests::exportOriginalHonoursTheCopyPlan() {
    QFETCH(QStringList, encodeArgs);
    QFETCH(QString, suffix);
    QFETCH(QString, wantVideo);
    QFETCH(QStringList, wantAudios);

    const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    QVERIFY(!ffmpegBin.isEmpty());
    const QString src = m_dir.filePath(QStringLiteral("plan-%1.%2")
                                           .arg(QString::fromUtf8(QTest::currentDataTag())
                                                    .replace(' ', '-'), suffix));
    QStringList make{"-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                     "testsrc=size=64x48:rate=25:duration=3", "-f", "lavfi", "-i",
                     "sine=frequency=440:duration=3", "-shortest"};
    make += encodeArgs;
    make << "-y" << src;
    QProcess proc;
    proc.start(ffmpegBin, make);
    QVERIFY(proc.waitForFinished(60000));
    if (proc.exitCode() != 0)
        QSKIP("this ffmpeg cannot build that source");

    ThumbProvider provider;
    Backend backend(&provider, new FakeFilePicker);
    QSignalSpy doneSpy(&backend, &Backend::exportDone);
    QSignalSpy failedSpy(&backend, &Backend::exportFailed);
    QVERIFY(backend.load(QUrl::fromLocalFile(src)));
    waitForBackgroundWork(backend);

    const QString out = m_dir.filePath(QStringLiteral("plan-out-%1.mp4")
                                           .arg(QString::fromUtf8(QTest::currentDataTag())
                                                    .replace(' ', '-')));
    backend.exportClip(QUrl::fromLocalFile(out), 0.5, 2.0);
    QTRY_VERIFY_WITH_TIMEOUT(doneSpy.count() + failedSpy.count() > 0, 60000);
    QVERIFY(failedSpy.isEmpty());

    const ffmpeg::VideoInfo info = ffmpeg::probe(out);
    QVERIFY2(info.ok, qPrintable(info.error));
    QCOMPARE(info.videoCodec, wantVideo);
    QCOMPARE(info.audioCodecs, wantAudios);
}

// The two export paths no longer deserve the same duration assertion, so they
// no longer get one.
//
// A stream copy can only begin on a keyframe. ffmpeg covers that with an mp4
// edit list, so the clip is the one that was asked for, but the presented
// duration overshoots by a small whole number of frames. Measured, asking for
// 2.000s:
//
//     24 fps   -> 2.125000   (+0.1250)      60 fps        -> 2.033333 (+0.0333)
//     25 fps   -> 2.080000   (+0.0800)      30000/1001    -> 2.069733 (+0.0697)
//     30 fps   -> 2.066667   (+0.0667)
//
// so the bound is 0.25s: double the worst seen, and still an order of magnitude
// under the SECONDS of error a genuine keyframe snap would produce, which is the
// thing this assertion exists to catch. DO NOT tighten it back to equality. It
// was equality once, that claim is false for this path, and someone will
// otherwise spend a day chasing a ghost.
//
// The re-encode path keeps a much tighter bound, but not equality either, and
// that is the part worth writing down rather than leaving 0.01 looking like a
// number someone picked. "Exact to six decimal places" was wrong for THIS path
// too, not only for the copy - it just never showed, because every fixture had a
// round frame rate:
//
//     24 fps -> 2.000000     30 fps -> 2.000000     60 fps -> 2.000000
//     30000/1001 (NTSC) -> 2.002000
//
// One NTSC source is all it takes. 0.01s is inside a single frame at any rate we
// would meet and still catches a real regression, and it is a measurement, not a
// preference.
void BackendTests::exportDurationHoldsOnBothPaths_data() {
    QTest::addColumn<QString>("rate");
    QTest::addRow("24 fps") << QStringLiteral("24");
    QTest::addRow("30 fps") << QStringLiteral("30");
    QTest::addRow("29.97 fps") << QStringLiteral("30000/1001");
}

void BackendTests::exportDurationHoldsOnBothPaths() {
    QFETCH(QString, rate);
    const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    QVERIFY(!ffmpegBin.isEmpty());

    const QString src = m_dir.filePath(QStringLiteral("rate-%1.mp4").arg(rate).replace('/', '_'));
    QProcess make;
    make.start(ffmpegBin, {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"),
                           QStringLiteral("error"), QStringLiteral("-f"), QStringLiteral("lavfi"),
                           QStringLiteral("-i"),
                           QStringLiteral("testsrc=size=64x48:rate=%1:duration=6").arg(rate),
                           QStringLiteral("-g"), QStringLiteral("25"),
                           QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                           QStringLiteral("-y"), src});
    QVERIFY(make.waitForFinished(30000));
    QCOMPARE(make.exitCode(), 0);

    const auto exportAndMeasure = [&](int scaleHeight, const QString &name) {
        ThumbProvider provider;
        Backend backend(&provider, new FakeFilePicker);
        QSignalSpy doneSpy(&backend, &Backend::exportDone);
        QSignalSpy failedSpy(&backend, &Backend::exportFailed);
        if (!backend.load(QUrl::fromLocalFile(src)))
            return -1.0;
        waitForBackgroundWork(backend);
        const QString out = m_dir.filePath(name);
        backend.exportClip(QUrl::fromLocalFile(out), 1.0, 3.0, scaleHeight);
        bool finished = QTest::qWaitFor(
            [&] { return doneSpy.count() + failedSpy.count() > 0; }, 30000);
        if (!finished || !failedSpy.isEmpty())
            return -1.0;
        const ffmpeg::VideoInfo info = ffmpeg::probe(out);
        return info.ok ? info.duration : -1.0;
    };

    const double copied = exportAndMeasure(0, QStringLiteral("dur-copy.mp4"));
    QVERIFY2(copied > 0, "the stream copy did not produce a measurable file");
    QVERIFY2(qAbs(copied - 2.0) <= 0.25,
             qPrintable(QString("stream copy asked 2.000, got %1").arg(copied, 0, 'f', 6)));

    const double reencoded = exportAndMeasure(24, QStringLiteral("dur-reencode.mp4"));
    QVERIFY2(reencoded > 0, "the re-encode did not produce a measurable file");
    QVERIFY2(qAbs(reencoded - 2.0) <= 0.01,
             qPrintable(QString("re-encode asked 2.000, got %1").arg(reencoded, 0, 'f', 6)));
}

// Same shape of problem as the upscale one: Backend::exportClip checks the
// length, but trimArgs used to clamp to -t 0 and hand ffmpeg a command that
// writes an empty MP4. The refusal belongs at the bottom, where no caller can
// step over it.
void BackendTests::trimArgsRefuseAClipWithNoLength() {
    const QString src = QStringLiteral("/tmp/in.mp4");
    const QString dst = QStringLiteral("/tmp/out.mp4");

    QVERIFY(ffmpeg::trimArgs(src, dst, 2.0, 2.0).isEmpty());
    QVERIFY(ffmpeg::trimArgs(src, dst, 5.0, 1.0).isEmpty());

    // The positive control: a clip with length still produces a command, and it
    // still carries the length it was asked for.
    const QStringList args = ffmpeg::trimArgs(src, dst, 2.0, 5.5);
    QVERIFY(!args.isEmpty());
    QVERIFY(args.contains(QStringLiteral("3.500")));
}

QTEST_MAIN(BackendTests)
#include "backend_tests.moc"
