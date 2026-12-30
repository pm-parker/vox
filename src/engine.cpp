#include "engine.h"
#include "tinyasr_engine.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QThread>

namespace {
// The catalog: every model duckvox can download, with the exact flags its
// sherpa-onnx-offline invocation takes. URLs and sizes verified by HEAD
// request + probe extraction on 2026-11-10; all three archives unpack to
// <dirName>/ with the files listed.
//
// tinyasr packages (kind "tinyasr") are listed FIRST so the first entry —
// the default when settings have no model yet — is tinyasr-zh. They are
// only present when the binary links libtinyasr (VOX_TINYASR); a build
// without it keeps the sherpa-onnx catalog and SenseVoice as default.
QVector<ModelSpec> buildCatalog() {
    QVector<ModelSpec> out;
#ifdef VOX_TINYASR
    for (const TinyasrEngine::Spec &s : TinyasrEngine::catalogSpecs()) {
        out.append({s.id, s.name, s.detail, s.archiveUrl, QStringLiteral("tinyasr"), s.file + ".tzf",
                    QString(), s.bytes, QStringLiteral("tinyasr"), {}, s.lang, s.file + ".tzf", true});
    }
#endif
    out.append({"sense-voice", "SenseVoice",
         QObject::tr("zh/en/ja/ko/yue · punctuation + numbers · ~230 MB"),
         "https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/"
         "sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17.tar.bz2",
         "sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17",
         "model.int8.onnx", "tokens.txt", 163'000'000, "sense-voice",
         {}, QString(), QString(), false});
    out.append({"paraformer", "Paraformer",
         QObject::tr("zh + en · fastest decode, no punctuation · ~1 GB"),
         "https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/"
         "sherpa-onnx-paraformer-zh-2024-03-09.tar.bz2",
         "sherpa-onnx-paraformer-zh-2024-03-09",
         "model.int8.onnx", "tokens.txt", 997'000'000, "paraformer",
         {}, QString(), QString(), false});
    out.append({"zipformer", "Zipformer (multilingual)",
         QObject::tr("zh/en streaming-quality transducer · ~310 MB"),
         "https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/"
         "sherpa-onnx-zipformer-zh-en-2023-11-22.tar.bz2",
         "sherpa-onnx-zipformer-zh-en-2023-11-22",
         // File names per the sherpa-onnx model docs: epoch-34-avg-19, int8
         // encoder/joiner, fp32 decoder (the archive ships no int8 decoder).
         "encoder-epoch-34-avg-19.int8.onnx", "tokens.txt", 312'000'000, "transducer",
         {}, QString(), QString(), false});
    return out;
}
} // namespace

const QVector<ModelSpec> &Engine::catalogSpecs() {
    static const QVector<ModelSpec> catalog = buildCatalog();
    return catalog;
}

QVariantList Engine::catalog() const {
    QVariantList list;
    for (const ModelSpec &entry : catalogSpecs()) {
        const bool installed = QFileInfo::exists(targetPath(entry));
        QVariantMap row;
        row.insert("id", entry.id);
        row.insert("name", entry.name);
        row.insert("detail", entry.detail);
        row.insert("installed", installed);
        // QML uses these to shape the picker: `kind` picks the engine
        // (tinyasr models carry their language; sherpa ones use the
        // language tabs), `bytes` sizes the download button label.
        row.insert("kind", entry.kind);
        row.insert("bytes", entry.bytes);
        row.insert("lang", entry.lang);
        list.append(row);
    }
    return list;
}

// Where a spec's primary file lives once installed: sherpa archives unpack
// to <dirName>/<modelFile>; tinyasr .gz files land flat in <models>/tinyasr/.
QString Engine::targetPath(const ModelSpec &s) const {
    return s.kind == "tinyasr" ? TinyasrEngine::packagePath(m_dir, s.fileName)
                                : m_dir + "/" + s.dirName + "/" + s.modelFile;
}

void Engine::setModel(const QString &model) {
    for (const ModelSpec &entry : catalogSpecs()) {
        if (entry.id == model && m_model != model) {
            m_model = model;
            refresh();
            // refresh() only signals when the phase flips; switching between
            // two installed models stays "ready", yet `model` (NOTIFY
            // phaseChanged) did change and the store must persist it.
            emit phaseChanged();
            return;
        }
    }
}

const ModelSpec &Engine::spec() const {
    for (const ModelSpec &entry : catalogSpecs())
        if (entry.id == m_model)
            return entry;
    return catalogSpecs().first();
}

Engine::Engine(const QString &modelsDirectory, QObject *parent)
    : QObject(parent),
      m_dir(modelsDirectory.isEmpty()
                ? QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/duckvox/models"
                : modelsDirectory) {
    QDir().mkpath(m_dir);
    m_bin = findBin(m_dir);
#ifdef VOX_TINYASR
    connectTinyasr();
#endif

    // Download progress comes from the growing file on disk, not curl's
    // progress bar: robust against every buffering surprise.
    m_progressTimer.setInterval(400);
    connect(&m_progressTimer, &QTimer::timeout, this, &Engine::pollProgress);
    connect(&m_fetch, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                // A tinyasr shared file (VAD / tinylid) is in flight: it has
                // its own tail and does not touch m_downloading.
                if (m_phase == "extracting" && !m_sharedQueue.isEmpty()) {
                    unpackShared();
                    return;
                }
                if (!m_downloading)
                    return;
                if (code != 0 || status != QProcess::NormalExit) {
                    m_progressTimer.stop();
                    m_downloading = false;
                    QFile::remove(m_dir + "/asr.tar.bz2");
                    m_error = tr("Model download failed. Check the network and try again.");
                    setPhase("error");
                    return;
                }
                finishDownload();
            });
    connect(&m_fetch, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (!m_downloading)
            return;
        m_downloading = false;
        m_progressTimer.stop();
        QFile::remove(m_dir + "/asr.tar.bz2");
        m_error = tr("Model download failed: curl could not run. Check the network and try again.");
        setPhase("error");
    });

    // Extraction tail for the async unpacker: verify the expected files
    // landed, drop the archive either way, flip the phase.
    connect(&m_unpacker, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                if (m_phase != "extracting")
                    return; // stale signal (e.g. remove() killed the run)
                finishExtraction(code == 0 && status == QProcess::NormalExit);
            });
    connect(&m_unpacker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (m_phase != "extracting")
            return;
        finishExtraction(false);
    });

    m_watchdog.setSingleShot(true);
    m_watchdog.setInterval(30000);
    connect(&m_watchdog, &QTimer::timeout, this, [this] {
        if (m_worker.state() != QProcess::NotRunning)
            m_worker.kill();
        if (m_busy) {
            m_busy = false;
            emit busyChanged();
        }
        emit failed(tr("Recognition timed out. The model may be too heavy for this machine."));
    });
    connect(&m_worker, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                m_watchdog.stop();
                const bool wasBusy = m_busy;
                if (m_busy) {
                    m_busy = false;
                    emit busyChanged();
                }
                // Not busy means the watchdog already killed this run and
                // reported the timeout; a second "exited with an error"
                // would overwrite that clearer message.
                if (!wasBusy)
                    return;
                if (code != 0 || status != QProcess::NormalExit) {
                    emit failed(tr("The recognition engine exited with an error."));
                    return;
                }
                const QString text = parseOutput(m_worker.readAllStandardOutput() + m_worker.readAllStandardError());
                if (text.isEmpty())
                    emit failed(tr("Nothing recognizable in that recording — try again a bit closer to the mic."));
                else
                    emit transcribed(text);
            });

    refresh();
}

#ifdef VOX_TINYASR
// The in-process engine. Its result signals are forwarded as this Engine's
// own, so Backend needs no change for tinyasr models; busy() reports either.
void Engine::connectTinyasr() {
    m_tinyasr = new TinyasrEngine(m_dir, this);
    connect(m_tinyasr, &TinyasrEngine::transcribed, this, [this] {
        m_busy = false;
        emit busyChanged();
    });
    connect(m_tinyasr, &TinyasrEngine::transcribed, this, &Engine::transcribed);
    connect(m_tinyasr, &TinyasrEngine::failed, this, [this](const QString &message) {
        m_busy = false;
        emit busyChanged();
        emit failed(message);
    });
}

// Tail of one shared-file download: gunzip <models>/shared.gz to its final
// name, then start the next in the queue or finish the install.
void Engine::unpackShared() {
    const TinyasrEngine::SharedSpec s = m_sharedQueue.takeFirst();
    Q_UNUSED(s);
    const QString archive = m_dir + "/shared.gz";
    QFile::remove(m_sharedTarget);
    QProcess gunzip;
    gunzip.start("gzip", {"-dc", archive});
    QFile out(m_sharedTarget);
    const bool started = out.open(QIODevice::WriteOnly) && gunzip.waitForStarted(3000);
    if (started) {
        while (gunzip.state() == QProcess::Running || gunzip.bytesAvailable() > 0) {
            gunzip.waitForReadyRead(5000);
            out.write(gunzip.readAllStandardOutput());
        }
    }
    out.close();
    QFile::remove(archive);
    const bool ok = started && gunzip.exitStatus() == QProcess::NormalExit && gunzip.exitCode() == 0
                    && QFileInfo(m_sharedTarget).size() > 100;
    if (!ok) {
        QFile::remove(m_sharedTarget);
        m_sharedQueue.clear();
        m_error = tr("Could not download the tinyasr shared files (VAD / language id).");
        setPhase("error");
        return;
    }
    if (m_sharedQueue.isEmpty()) {
        finishExtraction(true);
        return;
    }
    m_sharedTarget = TinyasrEngine::packagePath(m_dir, m_sharedQueue.first().fileName);
    m_fetch.start("curl", {"-fL", "--no-progress-meter", "-o", archive, m_sharedQueue.first().archiveUrl});
    if (!m_fetch.waitForStarted(3000)) {
        m_sharedQueue.clear();
        m_error = tr("Model download failed: install curl first.");
        setPhase("error");
    }
}
#else
void Engine::unpackShared() {}
#endif

bool Engine::busy() const {
    if (m_busy)
        return true;
#ifdef VOX_TINYASR
    if (m_tinyasr && m_tinyasr->busy())
        return true;
#endif
    return false;
}

Engine::~Engine() {
    if (m_worker.state() != QProcess::NotRunning) {
        m_worker.kill();
        m_worker.waitForFinished(1000);
    }
    if (m_fetch.state() != QProcess::NotRunning) {
        m_fetch.kill();
        m_fetch.waitForFinished(1000);
    }
    if (m_unpacker.state() != QProcess::NotRunning) {
        m_unpacker.kill();
        m_unpacker.waitForFinished(1000);
    }
}

QString Engine::findBin(const QString &modelsDirectory) {
    // The package installs sherpa-onnx-offline into /usr/bin; a copy dropped
    // next to the models wins so a hand-placed build can be tested first.
    const QString bundled = modelsDirectory + "/sherpa-onnx-offline";
    if (QFileInfo(bundled).isExecutable())
        return bundled;
    const QString system = QStandardPaths::findExecutable("sherpa-onnx-offline");
    return QFileInfo(system).isExecutable() ? system : QString();
}

void Engine::setPhase(const QString &phase) {
    if (m_phase == phase)
        return;
    m_phase = phase;
    emit phaseChanged();
}

void Engine::refresh() {
    if (m_downloading || m_phase == "extracting")
        return;
    const ModelSpec &active = spec();
    bool ready;
    if (active.kind == "tinyasr") {
#ifdef VOX_TINYASR
        ready = m_tinyasr && m_tinyasr->ready(active.id);
#else
        ready = false;
#endif
    } else {
        ready = QFileInfo::exists(targetPath(active)) && !findBin(m_dir).isEmpty();
    }
    if (ready || m_phase == "error")
        m_error.clear();
    setPhase(ready ? "ready" : "not-installed");
    m_bin = findBin(m_dir);
    if (ready)
        m_progress = 100;
}

void Engine::install() {
    if (m_downloading || m_phase == "ready" || m_phase == "extracting")
        return;
    const ModelSpec &active = spec();
    m_error.clear();
    m_progress = 0;
    setPhase("downloading");
    m_downloading = true;
    // --location follows the release redirect; --fail makes a 404 page exit
    // non-zero instead of being saved as a "model"; --continue-at resumes a
    // partial download after a network drop.
    // tinyasr archives are .gz (gunzip in place), sherpa ones .tar.bz2.
    const bool gz = active.compressed;
    m_fetch.start("curl", {"-fL", "--continue-at", "-", "--no-progress-meter",
                           "-o", m_dir + (gz ? "/asr.gz" : "/asr.tar.bz2"), active.archiveUrl});
    if (!m_fetch.waitForStarted(3000)) {
        m_downloading = false;
        m_error = tr("Model download failed: install curl first.");
        setPhase("error");
        return;
    }
    m_progressTimer.start();
}

void Engine::pollProgress() {
    if (!m_downloading)
        return;
    const QString archive = m_dir + (spec().compressed ? "/asr.gz" : "/asr.tar.bz2");
    const qint64 got = QFileInfo(archive).size();
    m_progress = int(qBound<qint64>(1, got * 100 / spec().bytes, qint64(99)));
    emit phaseChanged();
}

void Engine::finishDownload() {
    m_progressTimer.stop();
    m_downloading = false;
    if (spec().compressed) {
        if (finishGzip())
            fetchShared();
        return;
    }
    const QString archive = m_dir + "/asr.tar.bz2";
    const qint64 got = QFileInfo(archive).size();
    if (got < 1000) {
        QFile::remove(archive);
        m_error = tr("Model download failed. Check the network and try again.");
        setPhase("error");
        return;
    }
    setPhase("extracting");
    // Unpack OFF the GUI thread: a synchronous waitForFinished here froze
    // hotkeys, the control socket and the window for as long as tar needed
    // (tens of seconds on these archives, against a 10 min timeout).
    // m_unpacker's finished/error connects (constructor) call
    // finishExtraction when it lands.
    m_unpacker.setWorkingDirectory(m_dir);
    m_unpacker.start("tar", {"xjf", archive});
    if (!m_unpacker.waitForStarted(3000))
        finishExtraction(false);
}

// tinyasr: the .gz is decompressed straight to its final name under
// <models>/tinyasr/ (tinyasr_load_file streams the .tzf, so no extraction
// directory is needed). Synchronous: these files are 2–50 MB and gunzip
// takes well under a second, unlike the 1 GB sherpa tarballs above.
bool Engine::finishGzip() {
#ifdef VOX_TINYASR
    const QString archive = m_dir + "/asr.gz";
    const ModelSpec &active = spec();
    const QString target = targetPath(active);
    QFile::remove(target);
    QProcess gunzip;
    gunzip.start("gzip", {"-dc", archive});
    QFile out(target);
    if (!out.open(QIODevice::WriteOnly) || !gunzip.waitForStarted(3000)) {
        QFile::remove(archive);
        QFile::remove(target);
        m_error = tr("Could not unpack the model: install gzip first.");
        setPhase("error");
        return false;
    }
    // Stream through rather than waitForFinished+readAll: a 50 MB buffer
    // on the heap is wasteful and the chunked copy is just as short.
    while (gunzip.state() == QProcess::Running || gunzip.bytesAvailable() > 0) {
        gunzip.waitForReadyRead(5000);
        out.write(gunzip.readAllStandardOutput());
    }
    out.close();
    QFile::remove(archive);
    const bool ok = gunzip.exitStatus() == QProcess::NormalExit && gunzip.exitCode() == 0
                    && QFileInfo(target).size() > 1000;
    if (!ok) {
        QFile::remove(target);
        m_error = tr("The downloaded model archive could not be extracted.");
        setPhase("error");
        return false;
    }
    return true;
#else
    return false;
#endif
}

// tinyasr: fetch whatever shared files the selected package still lacks
// (VAD always; tinylid when the recognition language is "auto"), one after
// another through the same m_fetch process, then finish like tar would.
void Engine::fetchShared() {
#ifdef VOX_TINYASR
    m_sharedQueue.clear();
    if (!m_tinyasr->vadInstalled())
        m_sharedQueue.append(TinyasrEngine::vadSpec());
    if (!m_tinyasr->lidInstalled())
        m_sharedQueue.append(TinyasrEngine::lidSpec()); // always: "auto" is the default language
    if (m_sharedQueue.isEmpty()) {
        finishExtraction(true);
        return;
    }
    setPhase("extracting");
    m_sharedTarget = TinyasrEngine::packagePath(m_dir, m_sharedQueue.first().fileName);
    m_fetch.start("curl", {"-fL", "--no-progress-meter", "-o", m_dir + "/shared.gz",
                           m_sharedQueue.first().archiveUrl});
    if (!m_fetch.waitForStarted(3000)) {
        m_error = tr("Model download failed: install curl first.");
        setPhase("error");
    }
#else
    finishExtraction(false);
#endif
}

// Shared tail of the async extraction: verify the expected files landed,
// clean the archive either way, and flip the phase.
void Engine::finishExtraction(bool ok) {
    QFile::remove(m_dir + "/asr.tar.bz2");
    QFile::remove(m_dir + "/shared.gz");
    m_bin = findBin(m_dir);
    const ModelSpec &active = spec();
    bool present;
    if (active.kind == "tinyasr") {
#ifdef VOX_TINYASR
        present = m_tinyasr && m_tinyasr->ready(active.id);
#else
        present = false;
#endif
    } else {
        present = !m_bin.isEmpty() && QFileInfo::exists(targetPath(active));
    }
    if (ok && present) {
        m_progress = 100;
        setPhase("ready");
        return;
    }
    m_error = ok ? tr("The model archive did not contain what duckvox expected.")
                 : tr("The downloaded model archive could not be extracted.");
    setPhase("error");
}

void Engine::remove() {
    if (m_unpacker.state() != QProcess::NotRunning) {
        m_unpacker.kill();
        m_unpacker.waitForFinished(1000);
    }
    const ModelSpec &active = spec();
    if (active.kind == "tinyasr") {
#ifdef VOX_TINYASR
        // Drop the resident recognizer before the file goes away.
        if (m_tinyasr)
            m_tinyasr->unload(active.lang);
#endif
        QFile::remove(targetPath(active));
        // Shared files stay: another tinyasr package may be using them.
    } else {
        QDir(m_dir + "/" + active.dirName).removeRecursively();
    }
    QFile::remove(m_dir + "/asr.tar.bz2");
    QFile::remove(m_dir + "/asr.gz");
    m_progress = 0;
    refresh();
}

// sherpa-onnx 2.x prints one JSON object per file ("text" holds the
// transcript) and dumps its whole config to stderr; older builds print a
// plain "Recognized text:" line. Only those two forms are transcript —
// everything else on the stream is log chatter and must never reach the
// text pipeline, which would happily "punctuate" it.
QString Engine::parseOutput(const QByteArray &raw) {
    const QStringList lines = QString::fromUtf8(raw).split('\n', Qt::SkipEmptyParts);
    QStringList jsonTexts;
    QStringList prefixed;
    for (QString line : lines) {
        line = line.trimmed();
        if (line.startsWith('{')) {
            const QJsonObject object = QJsonDocument::fromJson(line.toUtf8()).object();
            const QString text = object.value("text").toString().trimmed();
            if (!text.isEmpty())
                jsonTexts.append(text);
            continue;
        }
        for (const char *prefix : {"Recognized text:", "Text:"}) {
            const QString head = QString::fromLatin1(prefix);
            if (line.startsWith(head, Qt::CaseInsensitive)) {
                const QString text = line.mid(head.size()).trimmed();
                if (!text.isEmpty())
                    prefixed.append(text);
                break;
            }
        }
    }
    if (!jsonTexts.isEmpty())
        return jsonTexts.join(' ').trimmed();
    return prefixed.join(' ').trimmed();
}

void Engine::transcribe(const QString &wavPath, const QString &language, bool useItn) {
    if (m_busy)
        return;
    const ModelSpec &active = spec();
    if (active.kind == "tinyasr") {
#ifdef VOX_TINYASR
        if (m_phase != "ready" || !m_tinyasr) {
            emit failed(tr("The speech model is not installed yet — press M in the window to download it once."));
            return;
        }
        m_busy = true;
        emit busyChanged();
        m_tinyasr->transcribe(wavPath, language);
#else
        Q_UNUSED(wavPath)
        Q_UNUSED(language)
        Q_UNUSED(useItn)
        emit failed(tr("This build has no tinyasr support."));
#endif
        return;
    }
    if (m_phase != "ready" || m_bin.isEmpty()) {
        emit failed(tr("The speech model is not installed yet — press M in the window to download it once."));
        return;
    }
    const QString root = m_dir + "/" + active.dirName;
    // Flag names follow the 2.x CLI. SenseVoice natively punctuates and
    // inverse-normalizes; Paraformer and Zipformer transducers need the
    // shared encoder/decoder/joiner triple. Language and ITN flags are
    // SenseVoice-only — the other kinds ignore those settings.
    QStringList args;
    if (active.kind == "sense-voice") {
        args << "--sense-voice-model=" + root + "/" + active.modelFile;
    } else if (active.kind == "paraformer") {
        args << "--paraformer-model=" + root + "/" + active.modelFile;
    } else {
        // Offline transducers take the encoder/decoder/joiner triple; there is
        // no --zipformer2-model flag, and sherpa-onnx exits on unknown flags.
        args << "--encoder=" + root + "/" + active.modelFile
             << "--decoder=" + root + "/decoder-epoch-34-avg-19.onnx"
             << "--joiner=" + root + "/joiner-epoch-34-avg-19.int8.onnx";
    }
    args << "--tokens=" + root + "/" + active.tokensFile;
    if (active.kind == "sense-voice") {
        args << "--sense-voice-use-itn=" + (useItn ? QStringLiteral("true") : QStringLiteral("false"))
             << "--sense-voice-language=" + (language.isEmpty() ? QStringLiteral("auto") : language);
    }
    args << "--num-threads=" + QString::number(qMax(1, QThread::idealThreadCount() - 1))
         << wavPath;
    m_worker.start(m_bin, args);
    if (!m_worker.waitForStarted(5000)) {
        emit failed(tr("The recognition engine could not start."));
        return;
    }
    m_busy = true;
    emit busyChanged();
    // The watchdog must outlast a legitimately long take: a fixed 30 s cut
    // off anything past ~60 s of audio on a laptop CPU (RTF ~0.5) even though
    // the recorder allows 120 s. Budget 30 s plus the audio's own length.
    const qint64 audioMs = qMax<qint64>(0, QFileInfo(wavPath).size() - 44) / 32; // s16le mono 16 kHz
    m_watchdog.start(int(qMin<qint64>(30000 + audioMs, 10 * 60 * 1000)));
}
