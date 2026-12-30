#include <QDir>
#include <QFile>
#include <QTemporaryDir>
// DuckVox test suite. Needs the QtTest include path, which .clangd provides
// for clangd (qmake supplies it to the real build).
#include <QtTest>

#include "backend.h"
#include "engine.h"
#include "inserter.h"
#include "recorder.h"
#include "store.h"
#include "textpipeline.h"
#include "theme.h"
#include "translator.h"

using namespace Qt::Literals::StringLiterals;

class VoxTests : public QObject {
    Q_OBJECT

private slots:
    void storeSettingsRoundTrip()
    {
        QTemporaryDir dir;
        {
            Store store(dir.path());
            store.setPunctStyle("en");
            store.setAutoInsert(true);
            store.setAutoStop(false);
        }
        Store reopened(dir.path());
        QCOMPARE(reopened.punctStyle(), "en");
        QVERIFY(reopened.autoInsert());
        QVERIFY(!reopened.autoStop());
    }

    // A fresh install starts on tinyasr (the catalog's first entry), not
    // SenseVoice. The engine resolves an unknown id to its first entry, so
    // a sherpa-only binary that never heard of tinyasr still lands safely.
    void storeDefaultsToTinyasrModel()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        QCOMPARE(store.model(), QStringLiteral(VOX_DEFAULT_MODEL));
        QCOMPARE(store.model(), QStringLiteral("tinyasr-zh"));
        store.setModel("sense-voice");
        QCOMPARE(store.model(), QStringLiteral("sense-voice"));
    }

    void storeAppliesDictionaryLongestFirst()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        store.addWord("gpt four", "GPT-4");
        store.addWord("four", "4");
        QCOMPARE(store.applyDictionary("say gpt four and four please"), "say GPT-4 and 4 please");
        store.removeWord("gpt four");
        QCOMPARE(store.applyDictionary("say gpt four and four please"), "say gpt 4 and 4 please");
    }

    void storeHistoryCapsAndPersists()
    {
                        QTemporaryDir dir;
                        {
                                    Store store(dir.path());
                                    for (int i = 0; i < 55; ++i)
                                                store.addHistory(QStringLiteral("line %1").arg(i));
                                    QVERIFY(store.history().size() <= 50);
                        }
        Store reopened(dir.path());
        QCOMPARE(reopened.history().size(), 50);
    }

    void themeFallsBack()
    {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QStringLiteral("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QStringLiteral("black"));
    }

    void themeReadsAccent()
    {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        QFile colors(dir.path() + "/theme/colors.toml");
        QVERIFY(colors.open(QIODevice::WriteOnly));
        colors.write("accent = \"#112233\"\n");
        colors.close();

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QStringLiteral("#112233"));
        QCOMPARE(theme.accentForeground(), QStringLiteral("white"));
    }

    void themeFollowsHyprlandRounding()
    {
        QTemporaryDir dir;
        const QString response = dir.filePath("response.json"), command = dir.filePath("hyprctl");
        auto write = [](const QString &path, const QByteArray &data) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
        };
        QVERIFY(write(command, "#!/bin/sh\ncat '" + response.toUtf8() + "'\n"));
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(write(response, "{\"int\":0}"));

        Theme theme(dir.path(), nullptr, command);
        QCOMPARE(theme.radius(), 0);
        QVERIFY(write(response, "{\"int\":6}"));
        QTRY_COMPARE(theme.radius(), 6);
    }

    void translatorFallsBackToEnglish()
    {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QStringLiteral("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile()
    {
        QTemporaryDir dir;
        write(dir.path() + "/language", "pt-BR\n");
        write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})");
        write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})");

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QStringLiteral("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QStringLiteral("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QStringLiteral("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorPicksPluralForms()
    {
        QCOMPARE(Translator::pluralCategory("ar", 11), QStringLiteral("many"));
        QCOMPARE(Translator::pluralCategory("ja", 1), QStringLiteral("other"));
    }

    // A finished take nobody is waiting for (backend idle) is scratch audio:
    // it must be deleted, not left in ~/.local/share/duckvox/takes forever.
    void backendDiscardsUnclaimedTake()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        Engine engine(dir.path() + "/models");
        Recorder recorder(dir.path() + "/takes");
        Inserter inserter;
        Backend backend(&store, &engine, &recorder, &inserter);

        const QString take = dir.path() + "/takes/take-1.wav";
        write(take, QByteArray(44, '\0'));
        QVERIFY(QFile::exists(take));
        emit recorder.stopped(take, QStringLiteral("manual"));
        QVERIFY(!QFile::exists(take));
        QCOMPARE(backend.state(), QStringLiteral("idle"));
    }

    void backendStartsIdleAndStaysQuietWithoutTakes()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        Engine engine(dir.path() + "/models");
        Recorder recorder(dir.path() + "/takes");
        Inserter inserter;
        Backend backend(&store, &engine, &recorder, &inserter);

        QCOMPARE(backend.state(), QStringLiteral("idle"));
        // Build-injected release version must always be present (vox.pro
        // VERSION in real builds, "dev" under the test harness).
        QVERIFY(!backend.version().isEmpty());
        backend.repeatLast(); // no takes yet — must not crash or invent text
        backend.dismissError();
        backend.copyLast();
        QCOMPARE(backend.state(), QStringLiteral("idle"));
        QVERIFY(backend.errorText().isEmpty());
        QVERIFY(backend.lastText().isEmpty());
    }

    void textPipelineDropsPunctuationOnly()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        store.setPunctStyle(QStringLiteral("cn"));

        // A recogniser run over silence returns a lone mark. It carries no
        // words, so it must not become a transcript.
        QVERIFY(TextPipeline::process(QStringLiteral("。"), store).isEmpty());
        QVERIFY(TextPipeline::process(QStringLiteral("，、。！？"), store).isEmpty());
        QVERIFY(TextPipeline::process(QStringLiteral("  . "), store).isEmpty());

        // Real speech of any kind survives, digits included.
        QCOMPARE(TextPipeline::process(QStringLiteral("你好。"), store), QStringLiteral("你好。"));
        QCOMPARE(TextPipeline::process(QStringLiteral("3.14"), store), QStringLiteral("3.14"));
    // cn style is the crostivoice habit: ASCII sentence marks become
    // full-width; digits keep their decimal/thousands separators.
    // "Yeah." -> "Yeah。" is intended behaviour, not a bug.
    QCOMPARE(TextPipeline::process(QStringLiteral("Yeah."), store), QStringLiteral("Yeah\u3002"));
    }

    // Chinese punctuation conversion must not touch URLs, domains, file
    // names, versions, clock times, or digit groups (issue #1, part 2).
    void textPipelineProtectsUrlsVersionsAndTimes()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        store.setPunctStyle(QStringLiteral("cn"));

        QCOMPARE(TextPipeline::process(QStringLiteral("打开 example.com 看看"), store),
                 QStringLiteral("打开 example.com 看看"));
        QCOMPARE(TextPipeline::process(QStringLiteral("访问 https://github.com/k2-fsa/sherpa-onnx 仓库"), store),
                 QStringLiteral("访问 https://github.com/k2-fsa/sherpa-onnx 仓库"));
        QCOMPARE(TextPipeline::process(QStringLiteral("这是 Node.js 脚本"), store),
                 QStringLiteral("这是 Node.js 脚本"));
        QCOMPARE(TextPipeline::process(QStringLiteral("版本 2.3.3 发布了"), store),
                 QStringLiteral("版本 2.3.3 发布了"));
        QCOMPARE(TextPipeline::process(QStringLiteral("会议在 10:30 开始"), store),
                 QStringLiteral("会议在 10:30 开始"));
        QCOMPARE(TextPipeline::process(QStringLiteral("数值 1,000 与 3.14 保持原样"), store),
                 QStringLiteral("数值 1,000 与 3.14 保持原样"));

        // Ordinary sentences still convert.
        QCOMPARE(TextPipeline::process(QStringLiteral("好的,谢谢"), store),
                 QStringLiteral("好的，谢谢"));
    }

    // Capitalization fires at sentence starts, not mid-identifier: an ASCII
    // dot only opens a sentence window when whitespace follows it.
    void textPipelineCapitalizesSentencesNotIdentifiers()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        store.setPunctStyle(QStringLiteral("en"));

        QCOMPARE(TextPipeline::process(QStringLiteral("hello world. this works"), store),
                 QStringLiteral("Hello world. This works"));
        QCOMPARE(TextPipeline::process(QStringLiteral("try example.com today"), store),
                 QStringLiteral("Try example.com today"));
        QCOMPARE(TextPipeline::process(QStringLiteral("运行 main.js 然后 done"), store),
                 QStringLiteral("运行 main.js 然后 done"));
    }

    // Full-width punctuation hugs its neighbours (no space before a latin
    // word), latin words gain spaces against CJK, Hangul counts as CJK.
    void textPipelineFixesCJKSpacing()
    {
        QTemporaryDir dir;
        Store store(dir.path());

        QCOMPARE(TextPipeline::process(QStringLiteral("你好，world"), store),
                 QStringLiteral("你好，world"));
        QCOMPARE(TextPipeline::process(QStringLiteral("你好,world"), store),
                 QStringLiteral("你好，world"));
        QCOMPARE(TextPipeline::process(QStringLiteral("使用Vue框架"), store),
                 QStringLiteral("使用 Vue 框架"));
        QCOMPARE(TextPipeline::process(QStringLiteral("안녕 world 测试"), store),
                 QStringLiteral("안녕 world 测试"));
    }

    // ASCII hot words match on word boundaries ("fourteen" keeps its
    // "four"); CJK keys stay literal, no \b semantics between hanzi.
    void storeAppliesDictionaryOnWordBoundaries()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        store.addWord("four", "4");
        store.addWord("节点", "Node.js");
        QCOMPARE(store.applyDictionary("fourteen and four"), "fourteen and 4");
        QCOMPARE(store.applyDictionary("说出 节点 这个词"), "说出 Node.js 这个词");
    }

    // Hot words land AFTER punctuation conversion, so an entry whose
    // replacement contains ASCII punctuation survives cn mode intact.
    void textPipelineAppliesHotWordsAfterPunctuation()
    {
        QTemporaryDir dir;
        Store store(dir.path());
        store.setPunctStyle(QStringLiteral("cn"));
        store.addWord("瑞克节点", "React Node.js");
        QCOMPARE(TextPipeline::process(QStringLiteral("说说瑞克节点吧"), store),
                 QStringLiteral("说说React Node.js吧"));
    }

    // tinyasr emits one JSON array per next(); segments carry "join": true
    // when they continue the previous one with no gap (every CJK character,
    // or a word glued to the last). Without the flag a space separates them —
    // but never before punctuation, and never doubled.
    void tinyasrJoinsTextsByJoinFlag()
    {
        // English: no join flags -> words separated by single spaces.
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(
            R"([{"text":"Ask","start":0.08},{"text":"not","start":0.48},{"text":"what","start":0.64},)"
            R"({"text":"your","start":0.8},{"text":"country","start":1.12},{"text":"can","start":1.36},)"
            R"({"text":"do","start":1.52},{"text":"for","start":1.68},{"text":"you.","start":1.84}])")}),
                 QStringLiteral("Ask not what your country can do for you."));
        // Chinese: every segment after the first is join=true -> no spaces.
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(
            R"([{"text":"不","start":0},{"text":"要","start":0.16,"join":true},{"text":"问","start":0.32,"join":true}])")}),
                 QStringLiteral("不要问"));
        // A later chunk continues the same sentence without a space; an
        // explicit flag is still what decides, not the chunk boundary.
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(R"([{"text":"你好"}])"),
                                          QStringLiteral(R"([{"text":"世界","join":true}])")}),
                 QStringLiteral("你好世界"));
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(R"([{"text":"Hello"}])"),
                                          QStringLiteral(R"([{"text":"world"}])")}),
                 QStringLiteral("Hello world"));
        // Punctuation attaches to the previous word; a stray leading space
        // in the segment is not doubled. Empty text, empty arrays and a
        // malformed chunk are all skipped, never fatal.
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(R"([{"text":"Hi"},{"text":"there"},{"text":"..."}])")}),
                 QStringLiteral("Hi there..."));
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(R"([{"text":"a"},{"text":" b"}])")}),
                 QStringLiteral("a b"));
        QCOMPARE(TinyasrEngine::joinTexts({QStringLiteral(R"([{"text":""},{"text":" x "}])"), QStringLiteral("[]"),
                                          QStringLiteral("not json")}),
                 QStringLiteral("x"));
        QCOMPARE(TinyasrEngine::joinTexts({}), QString());
    }

    // The user's pick resolves against what is actually installed: a direct
    // code wins if installed, a catalog id maps to its language, detection
    // is honoured only when its language is installed, else the first
    // installed package — and nothing installed resolves to nothing.
    void tinyasrResolvesLanguage()
    {
        const QStringList installed = {"en", "zh", "ja"};
        QCOMPARE(TinyasrEngine::resolveLanguage("zh", "", installed), QStringLiteral("zh"));
        QCOMPARE(TinyasrEngine::resolveLanguage("ZH", "", installed), QStringLiteral("zh"));
        QCOMPARE(TinyasrEngine::resolveLanguage("tinyasr-ja", "", installed), QStringLiteral("ja"));
        QCOMPARE(TinyasrEngine::resolveLanguage("auto", "zh", installed), QStringLiteral("zh"));
        // Detected a language the user has no package for: fall back, never fail.
        QCOMPARE(TinyasrEngine::resolveLanguage("auto", "ko", installed), QStringLiteral("en"));
        // Requested but not installed: fall through to detection.
        QCOMPARE(TinyasrEngine::resolveLanguage("ko", "ja", installed), QStringLiteral("ja"));
        QCOMPARE(TinyasrEngine::resolveLanguage("auto", "", installed), QStringLiteral("en"));
        QCOMPARE(TinyasrEngine::resolveLanguage("auto", "zh", {}), QString());
    }

    // readWav accepts exactly what Recorder writes (16 kHz, mono, s16) and
    // rejects anything else with a reason, scaling samples to [-1, 1).
    void tinyasrReadsWav()
    {
        QTemporaryDir dir;
        auto makeWav = [](quint32 sampleRate, quint16 channels, quint16 bits, const QByteArray &samples) {
            QByteArray b;
            auto put32 = [&b](quint32 v) { for (int i = 0; i < 4; ++i) b.append(char((v >> (8 * i)) & 0xff)); };
            auto put16 = [&b](quint16 v) { b.append(char(v & 0xff)); b.append(char(v >> 8)); };
            b.append("RIFF");
            put32(quint32(36 + samples.size()));
            b.append("WAVEfmt ");
            put32(16);
            put16(1);
            put16(channels);
            put32(sampleRate);
            put32(sampleRate * channels * bits / 8);
            put16(quint16(channels * bits / 8));
            put16(bits);
            b.append("data");
            put32(quint32(samples.size()));
            b.append(samples);
            return b;
        };
        bool ok = false;
        QString error;

        const QString good = dir.filePath(QStringLiteral("good.wav"));
        // Two s16 samples: 0 and +16384 (half-scale) -> 0.0 and 0.5.
        write(good, makeWav(16000, 1, 16, QByteArray::fromHex("0000004000")));
        QVector<float> pcm = TinyasrEngine::readWav(good, &ok, &error);
        QVERIFY2(ok, qPrintable(error));
        QCOMPARE(pcm.size(), 2);
        QCOMPARE(pcm[0], 0.0f);
        QCOMPARE(pcm[1], 0.5f);

        const QString wrongRate = dir.filePath(QStringLiteral("44k.wav"));
        write(wrongRate, makeWav(44100, 1, 16, QByteArray::fromHex("0000")));
        pcm = TinyasrEngine::readWav(wrongRate, &ok, &error);
        QVERIFY(!ok);
        QVERIFY2(error.contains("44100"), qPrintable(error));

        const QString stereo = dir.filePath(QStringLiteral("stereo.wav"));
        write(stereo, makeWav(16000, 2, 16, QByteArray::fromHex("00000000")));
        pcm = TinyasrEngine::readWav(stereo, &ok, &error);
        QVERIFY(!ok);
        QVERIFY(pcm.isEmpty());
        QVERIFY2(error.contains("2 ch"), qPrintable(error));

        const QString notWav = dir.filePath(QStringLiteral("x.wav"));
        write(notWav, QByteArray("OggSxxxx"));
        ok = true;
        TinyasrEngine::readWav(notWav, &ok, &error);
        QVERIFY(!ok);
        QVERIFY2(error.contains("RIFF"), qPrintable(error));
    }

    // The catalog is the single source of truth for both the engine picker
    // and the download URLs: ids are stable, languages are unique, and the
    // URL names the .tzf.gz the HF repo actually serves (GET-verified).
    void tinyasrCatalogIsConsistent()
    {
        const QVector<TinyasrEngine::Spec> &specs = TinyasrEngine::catalogSpecs();
        QVERIFY(specs.size() >= 5);
        QStringList langs;
        for (const TinyasrEngine::Spec &s : specs) {
            QCOMPARE(s.id, QStringLiteral("tinyasr-") + s.lang);
            QVERIFY(!s.file.isEmpty());
            QVERIFY2(s.archiveUrl.endsWith(QStringLiteral("/models/%1.tzf.gz").arg(s.file)),
                     qPrintable(s.archiveUrl));
            QVERIFY(s.bytes > 1'000'000);
            QVERIFY(!s.detail.isEmpty());
            QVERIFY(!langs.contains(s.lang));
            langs << s.lang;
        }
        QVERIFY(langs.contains("zh") && langs.contains("en"));
        QCOMPARE(TinyasrEngine::specById("tinyasr-zh")->lang, QStringLiteral("zh"));
        // The default model id must name a real catalog entry in this build.
        QVERIFY(TinyasrEngine::specById(QString::fromLatin1(VOX_DEFAULT_MODEL)));
        QCOMPARE(TinyasrEngine::specByLang("en")->id, QStringLiteral("tinyasr-en"));
        QVERIFY(!TinyasrEngine::specById("nope"));
        // English only ships as a 3-language bundle; the recognizer language
        // stays "en" while the file (and download URL) use the bundle stem.
        const TinyasrEngine::Spec *en = TinyasrEngine::specByLang("en");
        QCOMPARE(en->file, QStringLiteral("en-ru-uk"));
        QVERIFY(en->archiveUrl.endsWith(QStringLiteral("/models/en-ru-uk.tzf.gz")));
        QCOMPARE(en->bytes, 33'400'935);
        // Packages live flat under <models>/tinyasr/<file>, shared files included.
        QCOMPARE(TinyasrEngine::packagePath(QStringLiteral("/m"), QStringLiteral("zh.tzf")),
                 QStringLiteral("/m/tinyasr/zh.tzf"));
        QCOMPARE(TinyasrEngine::packagePath(QStringLiteral("/m"), *en),
                 QStringLiteral("/m/tinyasr/en-ru-uk.tzf"));
        QCOMPARE(TinyasrEngine::vadSpec().fileName, QStringLiteral("silero_vad.onnx"));
        QCOMPARE(TinyasrEngine::lidSpec().fileName, QStringLiteral("tinylid.bin"));
    }

private:
    static void write(const QString &path, const QByteArray &contents)
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(contents);
    }
};

QTEST_MAIN(VoxTests)
#include "vox_tests.moc"
