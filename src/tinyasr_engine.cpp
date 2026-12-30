#include "tinyasr_engine.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QThread>
#include <QtMath>

#ifdef VOX_TINYASR
#include <tinylid.h>
#include <tinyasr.h>
#endif

#include <cstring>

// Recognition runs in-process, so these are the only tunables. Beam 4 is
// tinyasr's documented default for full-context passes (1 = greedy, faster,
// less accurate; a dictation take is short enough that 4 is instant anyway).
// Threads mirror Engine's sherpa policy: leave one core to the GUI.
static constexpr uint32_t kBeam = 4;
static constexpr qsizetype kSampleRate = 16000;
static constexpr qsizetype kChunk = kSampleRate;              // push 1 s at a time
static constexpr qsizetype kMinSpeech = kSampleRate;          // tinylid needs ~1 s to judge

namespace {
const char *kVadFile = "silero_vad.onnx";
const char *kLidFile = "tinylid.bin";
const char *kVadUrl = "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models/silero_vad.onnx.gz";
const char *kLidUrl = "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models/tinylid.bin.gz";
const char *kModelUrl = "https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/models/%1.tzf.gz";

#ifdef VOX_TINYASR
QByteArray readFileOrEmpty(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
#endif

// The five languages SenseVoice covered, so switching the default engine
// loses no language. `file` is the .tzf stem on HuggingFace; it differs from
// `lang` only for the English package, which ships as a 3-language bundle.
// Sizes are the exact .gz download sizes (GET-verified 2026-12-30).
QVector<TinyasrEngine::Spec> buildCatalog()
{
    struct Row { const char *lang; const char *file; const char *detail; qint64 bytes; };
    static const Row rows[] = {
        {"zh",  "zh",        "zh · 36 MB · int4 Zipformer · punctuation", 37'248'428},
        {"en",  "en-ru-uk",  "en · 32 MB · int4 Zipformer · punctuation", 33'400'935},
        {"ja",  "ja",        "ja · 37 MB · Kanji + Kana", 38'764'152},
        {"ko",  "ko",        "ko · 36 MB", 37'771'646},
        {"yue", "yue",       "yue · 38 MB · Cantonese", 39'728'127},
    };
    QVector<TinyasrEngine::Spec> out;
    for (const Row &r : rows) {
        const QString file = QString::fromLatin1(r.file);
        out.append({QStringLiteral("tinyasr-") + QString::fromLatin1(r.lang), QString::fromLatin1(r.lang),
                    file,
                    QObject::tr("tinyasr · %1").arg(QString::fromLatin1(r.lang)), QObject::tr(r.detail),
                    QString::fromLatin1(kModelUrl).arg(file), r.bytes});
    }
    return out;
}

// Whether a loaded package recognizes in `lang`: tinyasr_file_new takes a
// code of tinyasr_lang in any case, or a plain language the model has
// variants of ("uz" matches "uz-Latn"). Checked after load so a mismatched
// package (renamed file, bad download) fails with our message, not the
// library's.
#ifdef VOX_TINYASR
bool hasLanguage(const tinyasr_models *h, const QString &lang)
{
    const uint32_t n = tinyasr_lang_count(h);
    for (uint32_t i = 0; i < n; ++i) {
        const QString code = QString::fromUtf8(tinyasr_lang(h, i));
        if (code.compare(lang, Qt::CaseInsensitive) == 0 || code.section('-', 0, 0).compare(lang, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}
#endif
} // namespace

const QVector<TinyasrEngine::Spec> &TinyasrEngine::catalogSpecs()
{
    static const QVector<Spec> catalog = buildCatalog();
    return catalog;
}

const TinyasrEngine::SharedSpec &TinyasrEngine::vadSpec()
{
    static const SharedSpec s = {QString::fromLatin1(kVadFile), QString::fromLatin1(kVadUrl), 1'900'000};
    return s;
}

const TinyasrEngine::SharedSpec &TinyasrEngine::lidSpec()
{
    static const SharedSpec s = {QString::fromLatin1(kLidFile), QString::fromLatin1(kLidUrl), 3'900'000};
    return s;
}

const TinyasrEngine::Spec *TinyasrEngine::specById(const QString &id)
{
    for (const Spec &s : catalogSpecs())
        if (s.id == id)
            return &s;
    return nullptr;
}

const TinyasrEngine::Spec *TinyasrEngine::specByLang(const QString &lang)
{
    for (const Spec &s : catalogSpecs())
        if (s.lang.compare(lang, Qt::CaseInsensitive) == 0)
            return &s;
    return nullptr;
}

QString TinyasrEngine::packagePath(const QString &modelsDirectory, const Spec &spec)
{
    return packagePath(modelsDirectory, spec.file + ".tzf");
}

QString TinyasrEngine::packagePath(const QString &modelsDirectory, const QString &fileName)
{
    return modelsDirectory + "/tinyasr/" + fileName;
}

bool TinyasrEngine::fileInstalled(const QString &modelsDirectory, const QString &fileName)
{
    const QFileInfo fi(packagePath(modelsDirectory, fileName));
    return fi.isFile() && fi.size() > 0;
}

TinyasrEngine::TinyasrEngine(const QString &modelsDirectory, QObject *parent)
    : QObject(parent), m_dir(modelsDirectory)
{
    QDir().mkpath(m_dir + "/tinyasr");
    m_worker.setObjectName(QStringLiteral("tinyasr-worker"));
}

TinyasrEngine::~TinyasrEngine()
{
    if (m_worker.isRunning()) {
        m_worker.quit();
        m_worker.wait(3000);
    }
    unload(QString());
}

bool TinyasrEngine::vadInstalled() const { return fileInstalled(m_dir, vadSpec().fileName); }
bool TinyasrEngine::lidInstalled() const { return fileInstalled(m_dir, lidSpec().fileName); }

bool TinyasrEngine::packageInstalled(const QString &specId) const
{
    const Spec *s = specById(specId);
    // fileInstalled takes a bare file name and applies packagePath itself.
    return s && fileInstalled(m_dir, s->file + ".tzf");
}

bool TinyasrEngine::ready(const QString &specId) const
{
    return packageInstalled(specId) && vadInstalled();
}

QStringList TinyasrEngine::installedLanguages() const
{
    QStringList out;
    for (const Spec &s : catalogSpecs())
        if (fileInstalled(m_dir, s.file + ".tzf"))
            out << s.lang;
    return out;
}

// --- resident model cache (all under m_mutex) ---

TinyasrEngine::Model *TinyasrEngine::loadLocked(const QString &lang, QString *error)
{
    if (Model *m = m_models.value(lang))
        return m;
#ifdef VOX_TINYASR
    char err[512] = {0};
    const QByteArray tzf = packagePath(m_dir, *specByLang(lang)).toUtf8();
    const QByteArray vad = packagePath(m_dir, kVadFile).toUtf8();
    tinyasr_models *h = tinyasr_load_file(tzf.constData(), vad.constData(), err, sizeof err);
    if (!h) {
        if (error)
            *error = QString::fromUtf8(err);
        return nullptr;
    }
    if (!hasLanguage(h, lang)) {
        tinyasr_free(h);
        if (error)
            *error = TinyasrEngine::tr("The %1 package does not recognize this language.").arg(lang);
        return nullptr;
    }
    tinyasr_set_threads(h, uint32_t(qMax(1, QThread::idealThreadCount() - 1)));
    auto *m = new Model{h, lang};
    m_models.insert(lang, m);
    return m;
#else
    Q_UNUSED(lang)
    if (error)
        *error = tr("This build has no tinyasr support.");
    return nullptr;
#endif
}

TinyasrEngine::Lid *TinyasrEngine::loadLidLocked(QString *error)
{
    if (m_lid)
        return m_lid;
#ifdef VOX_TINYASR
    const QByteArray bytes = readFileOrEmpty(packagePath(m_dir, kLidFile));
    if (bytes.isEmpty()) {
        if (error)
            *error = TinyasrEngine::tr("Language identification model is not downloaded.");
        return nullptr;
    }
    TinylidModel *h = tinylid_load(reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size()));
    if (!h) {
        if (error)
            *error = TinyasrEngine::tr("Language identification model could not be loaded.");
        return nullptr;
    }
    tinylid_set_threads(h, uint32_t(qMax(1, QThread::idealThreadCount() - 1)));
    m_lid = new Lid{h};
    return m_lid;
#else
    Q_UNUSED(error)
    return nullptr;
#endif
}

void TinyasrEngine::unload(const QString &lang)
{
    QMutexLocker lock(&m_mutex);
#ifdef VOX_TINYASR
    if (lang.isEmpty()) {
        for (Model *m : std::as_const(m_models))
            tinyasr_free(static_cast<tinyasr_models *>(m->handle));
        qDeleteAll(m_models);
        m_models.clear();
        if (m_lid) {
            tinylid_free(static_cast<TinylidModel *>(m_lid->handle));
            delete m_lid;
            m_lid = nullptr;
        }
        return;
    }
    if (Model *m = m_models.take(lang)) {
        tinyasr_free(static_cast<tinyasr_models *>(m->handle));
        delete m;
    }
#else
    Q_UNUSED(lang)
#endif
}

// --- pure helpers (unit-tested) ---

QString TinyasrEngine::joinTexts(const QStringList &jsonArrays)
{
    // tinyasr marks a segment "join": true when it continues the previous
    // one with no gap (CJK characters, a word glued to the last). Without
    // the flag a space separates the two — unless a space is already there
    // or the next segment starts with punctuation ("you" + ".").
    QString out;
    for (const QString &chunk : jsonArrays) {
        const QJsonArray arr = QJsonDocument::fromJson(chunk.toUtf8()).array();
        for (const QJsonValue v : arr) {
            const QJsonObject o = v.toObject();
            const QString t = o.value("text").toString();
            if (t.isEmpty())
                continue;
            const bool join = o.value("join").toBool();
            if (!out.isEmpty() && !join && !out.endsWith(QLatin1Char(' '))
                && !t.startsWith(QLatin1Char(' '))
                && !QStringLiteral(".,!?;:)").contains(t.at(0))) {
                out += QLatin1Char(' ');
            }
            out += t;
        }
    }
    return out.trimmed();
}

QString TinyasrEngine::resolveLanguage(const QString &requested, const QString &detected,
                                       const QStringList &installed)
{
    if (installed.isEmpty())
        return {};
    // A direct code or catalog id the user picked, if that package exists.
    if (!requested.isEmpty() && requested != "auto") {
        const QString code = specById(requested) ? specById(requested)->lang : requested;
        for (const QString &l : installed)
            if (l.compare(code, Qt::CaseInsensitive) == 0)
                return l;
        // Requested but not installed: fall through to detection / default.
    }
    if (!detected.isEmpty()) {
        for (const QString &l : installed)
            if (l.compare(detected, Qt::CaseInsensitive) == 0)
                return l;
    }
    return installed.first();
}

// --- WAV reading: 16 kHz mono s16 (what Recorder writes) ---

QVector<float> TinyasrEngine::readWav(const QString &path, bool *ok, QString *error)
{
    *ok = false;
    if (error)
        error->clear();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("cannot open %1").arg(path);
        return {};
    }
    const QByteArray buf = f.readAll();
    if (buf.size() < 12 || !buf.startsWith("RIFF") || !buf.mid(8, 4).startsWith("WAVE")) {
        if (error)
            *error = QStringLiteral("not a RIFF/WAVE file");
        return {};
    }
    auto u16 = [&buf](qint64 at) -> quint16 {
        return quint16(quint8(buf.at(at)) | (quint8(buf.at(at + 1)) << 8));
    };
    auto u32 = [&buf, u16](qint64 at) -> quint32 {
        return quint32(u16(at)) | (quint32(u16(at + 2)) << 16);
    };
    quint32 sr = 0, ch = 0, bits = 0;
    qint64 dataOff = -1, dataLen = 0;
    qint64 off = 12;
    while (off + 8 <= buf.size()) {
        const quint32 ck = u32(off + 4);
        if (buf.mid(off, 4) == QLatin1String("fmt ") && ck >= 16 && off + 24 <= buf.size()) {
            ch = u16(off + 10);
            sr = u32(off + 12);
            bits = u16(off + 22);
        } else if (buf.mid(off, 4) == QLatin1String("data")) {
            dataOff = off + 8;
            dataLen = qMin<qint64>(ck, buf.size() - dataOff);
            break;
        }
        // RIFF: every chunk is word-aligned; an odd size carries one pad byte.
        off += 8 + ck + (ck % 2);
    }
    if (dataOff < 0 || sr != 16000 || ch != 1 || bits != 16) {
        if (error)
            *error = QStringLiteral("need 16 kHz mono s16 (got %1 Hz, %2 ch, %3 bit)").arg(sr).arg(ch).arg(bits);
        return {};
    }
    const qsizetype n = dataLen / 2;
    QVector<float> pcm(n);
    const char *d = buf.constData() + dataOff;
    for (qsizetype i = 0; i < n; ++i) {
        const qint16 s = qint16(quint8(d[2 * i]) | (quint8(d[2 * i + 1]) << 8));
        pcm[i] = float(s) / 32768.0f;
    }
    *ok = true;
    return pcm;
}

// --- transcription ---

void TinyasrEngine::finish(const QString &text, const QString &error)
{
    {
        QMutexLocker lock(&m_mutex);
        m_busy = false;
    }
    emit busyChanged();
    if (!error.isEmpty())
        emit failed(error);
    else
        emit transcribed(text);
}

void TinyasrEngine::transcribe(const QString &wavPath, const QString &language)
{
    {
        QMutexLocker lock(&m_mutex);
        if (m_busy)
            return;
        m_busy = true;
    }
    emit busyChanged();

    if (!m_worker.isRunning())
        m_worker.start();

    // Runs ON m_worker: the context object is a QObject living there, so
    // invokeMethod(this, …) would run it on the GUI thread instead.
    QMetaObject::invokeMethod(&m_worker, [this, wavPath, language] {
        QString error;
        QString text;
        do {
            bool ok = false;
            const QVector<float> pcm = readWav(wavPath, &ok, &error);
            if (!ok)
                break;
            const QStringList installed = installedLanguages();
            if (installed.isEmpty()) {
                error = tr("No tinyasr language package is installed.");
                break;
            }
            // Language identification: only in "auto", only with enough
            // speech to judge, and only among packages the user has.
            QString detected;
            if (language == "auto" && lidInstalled() && pcm.size() >= kMinSpeech) {
#ifdef VOX_TINYASR
                QMutexLocker lock(&m_mutex);
                if (Lid *lid = loadLidLocked(&error)) {
                    const QByteArray vad = readFileOrEmpty(packagePath(m_dir, kVadFile));
                    if (!vad.isEmpty()) {
                        tinylid_set_vad(static_cast<TinylidModel *>(lid->handle), reinterpret_cast<const uint8_t *>(vad.constData()), size_t(vad.size()));
                        char out[32] = {0};
                        float p = 0;
                        const QByteArray cands = installed.join(',').toUtf8();
                        if (tinylid_detect(static_cast<TinylidModel *>(lid->handle), pcm.constData(), size_t(pcm.size()),
                                           cands.constData(), out, sizeof out, &p) == 1)
                            detected = QString::fromUtf8(out);
                    }
                }
#endif
                if (!error.isEmpty())
                    break;
            }
            const QString resolved = resolveLanguage(language, detected, installed);
            if (resolved.isEmpty()) {
                error = tr("No installed tinyasr package matches language \"%1\".").arg(language);
                break;
            }
#ifdef VOX_TINYASR
            tinyasr_models *h = nullptr;
            {
                QMutexLocker lock(&m_mutex);
                if (Model *m = loadLocked(resolved, &error))
                    h = static_cast<tinyasr_models *>(m->handle);
            }
            if (!h)
                break;
            char err[512] = {0};
            const QByteArray langCode = resolved.toUtf8();
            tinyasr_file *f = tinyasr_file_new(h, langCode.constData(), kBeam, err, sizeof err);
            if (!f) {
                error = QString::fromUtf8(err);
                break;
            }
            const qsizetype total = qsizetype(pcm.size());
            for (qsizetype off = 0; off < total; off += kChunk) {
                const qsizetype n = qMin(kChunk, total - off);
                tinyasr_file_push(f, pcm.constData() + off, size_t(n));
            }
            tinyasr_file_finish(f);
            QStringList pieces;
            for (const char *ev = tinyasr_file_next(f); ev; ev = tinyasr_file_next(f))
                pieces << QString::fromUtf8(ev);
            tinyasr_file_free(f);
            text = joinTexts(pieces);
            if (text.isEmpty())
                error = tr("Nothing recognizable in that recording — try again a bit closer to the mic.");
#else
            Q_UNUSED(resolved)
            error = tr("This build has no tinyasr support.");
#endif
        } while (false);

        // Back to the GUI thread for the signal, like Engine's QProcess path.
        QMetaObject::invokeMethod(this, [this, text, error] { finish(text, error); }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
}
