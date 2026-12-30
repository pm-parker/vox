#pragma once

#include <QHash>
#include <QMetaObject>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QThread>
#include <QVector>
#include <memory>

// tinyasr: an in-process recognition backend (libtinyasr.a, C ABI) that
// implements the same contract as Engine's sherpa-onnx path —
// transcribe(wav, language) -> transcribed(text) | failed(message) — for
// ModelSpec entries whose kind is "tinyasr". Engine dispatches here.
//
// Why a separate class: the sherpa path spawns a process and parses its
// stdout; tinyasr links into the binary, so its lifecycle (load once, keep
// resident, one worker thread) and its failure modes (load errors from a
// corrupt .tzf, not a non-zero exit) differ enough that folding it into
// Engine would double every branch there.
//
// Model layout under <modelsDir>/<spec.dirName>/ (all downloaded as .gz and
// stored decompressed):
//   <lang>.tzf          the recognizer, one language per file
//   silero_vad.onnx     shared by every language (and by tinylid)
// tinylid.bin (language identification, 4 MiB) lives at the models root — it
// is needed only when the recognition language is "auto", so it is fetched
// lazily and shared by every tinyasr package.
//
// One tinyasr_models* is loaded per installed language and kept resident
// (~120 MiB RAM each). Languages not installed are absent from the map;
// "auto" therefore picks only among installed ones.
class TinyasrEngine : public QObject {
    Q_OBJECT
public:
    // A catalog entry for one tinyasr language package.
    struct Spec {
        QString id;         // "tinyasr-zh" — what settings store
        QString lang;       // tinyasr language code passed to the recognizer
        QString file;       // .tzf stem; == lang except for multi-language
                            // packages (en -> en-ru-uk.tzf)
        QString name;       // human label
        QString detail;     // one-line description
        QString archiveUrl; // .../TinyASR/resolve/main/models/<file>.tzf.gz
        qint64 bytes;       // download size in bytes, for progress
    };

    // Shared files every tinyasr package needs; installed once at the root.
    struct SharedSpec {
        QString fileName;   // "silero_vad.onnx"
        QString archiveUrl; // .../models/silero_vad.onnx.gz
        qint64 bytes;
    };

    explicit TinyasrEngine(const QString &modelsDirectory, QObject *parent = nullptr);
    ~TinyasrEngine() override;

    static const QVector<Spec> &catalogSpecs();
    static const SharedSpec &vadSpec();
    static const SharedSpec &lidSpec();
    static const Spec *specById(const QString &id);
    static const Spec *specByLang(const QString &lang);

    // Filesystem: tinyasr packages live flat under <dir>/models/<file>.
    static QString packagePath(const QString &modelsDirectory, const QString &fileName);
    // Installed path of a language package, honoring a multi-language file.
    static QString packagePath(const QString &modelsDirectory, const Spec &spec);
    static bool fileInstalled(const QString &modelsDirectory, const QString &fileName);
    bool vadInstalled() const;
    bool lidInstalled() const;
    bool packageInstalled(const QString &specId) const;

    // Everything a package needs to transcribe is on disk.
    bool ready(const QString &specId) const;
    // Language codes of every installed package (for the "auto" candidate list).
    QStringList installedLanguages() const;

    bool busy() const { return m_busy; }

    // Transcribe a 16 kHz mono s16 WAV off the GUI thread. language is
    // "auto" (tinylid picks among installed packages, falling back to the
    // first installed one when detection has no speech to go on) or a
    // catalog id / tinyasr code. Emits transcribed(text) once, or
    // failed(message), then busyChanged.
    void transcribe(const QString &wavPath, const QString &language);
    // Drop resident recognizers for a language (after remove()). Pass "" to
    // drop everything. Safe to call while a job runs: the job holds its own
    // reference.
    void unload(const QString &lang);

    // Testable pure helpers.
    // Concatenate the "text" fields of tinyasr_file_next JSON arrays
    // ([{"text":..,"start":..,"end":..,"join":?},...], ...) into one
    // string, honouring tinyasr's "join" flag (true = no space before).
    static QString joinTexts(const QStringList &jsonArrays);
    // Map the user's language setting to a tinyasr code given the installed
    // set: a direct code/id that is installed wins; otherwise "auto" with a
    // detection result; otherwise the first installed; else empty.
    static QString resolveLanguage(const QString &requested, const QString &detected,
                                   const QStringList &installed);
    // Read a 16 kHz mono s16 WAV into [-1, 1) samples; sets *ok and fills
    // *error with the reason when the file is missing or not that format.
    static QVector<float> readWav(const QString &path, bool *ok, QString *error);

signals:
    void transcribed(const QString &text);
    void failed(const QString &message);
    void busyChanged();

private:
    // Resident recognizer for one language, plus its VAD reference.
    struct Model {
        void *handle = nullptr; // tinyasr_models*
        QString lang;
    };
    struct Lid {
        void *handle = nullptr; // TinylidModel*
    };

    Model *loadLocked(const QString &lang, QString *error); // called with m_mutex held
    Lid *loadLidLocked(QString *error);
    void finish(const QString &text, const QString &error);

    QString m_dir;
    QMutex m_mutex;                 // guards m_models, m_lid, m_busy
    QHash<QString, Model *> m_models; // lang -> resident recognizer
    Lid *m_lid = nullptr;
    bool m_busy = false;
    QThread m_worker;               // one job at a time; started on first use
};

Q_DECLARE_METATYPE(TinyasrEngine::Spec)
