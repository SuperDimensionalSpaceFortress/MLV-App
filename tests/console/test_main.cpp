#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/test_artifacts.h"
#include "../common/test_runtime.h"
#include "../../platform/qt/PlaybackQualityPolicy.h"
#include "../../platform/qt/BatchWorkerPool.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLockFile>
#include <QThread>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QSettings>
#include <QStringList>
#include <QVariant>

#include <cstdio>
#include <iostream>
#include <map>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static int run_noisy_pipeline_helper()
{
    for (int index = 1; index <= 4000; ++index) {
        std::cerr << "NOISY-STDERR-" << index << "\n";
    }

    std::string line;
    if (!std::getline(std::cin, line)) {
        return 4;
    }
    std::cout << line << "\n";
    std::cout.flush();
    return 0;
}

static int run_pipeline_match_helper()
{
    std::string line;
    if (!std::getline(std::cin, line)) {
        return 5;
    }
    if (line != "PIPELINE-DATA") {
        std::cerr << "PIPELINE-DATA-MISMATCH:" << line << "\n";
        return 6;
    }
    std::string trailing;
    if (std::getline(std::cin, trailing)) {
        std::cerr << "PIPELINE-DATA-UNEXPECTED-TRAILING:" << trailing << "\n";
        return 7;
    }
    std::cerr << "PIPELINE-DATA-VERIFIED\n";
    return 0;
}

/* EXPORT-PIPELINE-OVERLAP-PROFILE-1: --pipeline-gated-reader <dir> plays an encoder that is slower than the render. It
 * reads nothing until <dir>/gate exists. A gate that holds "die" ends it with code 7, nothing read; "close" makes it
 * close its input and stay alive; "noise" makes it write to stderr without a pause for 10 s, nothing read; any other
 * gate makes it copy stdin to <dir>/out. <dir>/alive.lock is held while it runs, so a test can see that it started and
 * that it ended. Its waits for the gate and after "close" last at most 120 s each, and its reads and writes end when
 * the test's side of the pipe goes away, so it cannot outlive a test run that was killed for long. */
static int run_pipeline_gated_reader(const QString & dir)
{
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1) {
        return 10;
    }
#endif
    QLockFile alive(QDir(dir).filePath(QStringLiteral("alive.lock")));
    alive.setStaleLockTime(0);
    if (!alive.tryLock(0)) {
        return 11;
    }

    QFile gate(QDir(dir).filePath(QStringLiteral("gate")));
    QElapsedTimer waited;
    waited.start();
    while (!gate.open(QIODevice::ReadOnly)) {
        if (waited.elapsed() > 120000) {
            return 12;
        }
        QThread::msleep(5);
    }
    const QByteArray order = gate.readAll();
    if (order == "die") {
        return 7;
    }
    if (order == "close") {
        std::fclose(stdin);
        QThread::sleep(120);
        return 16;
    }
    if (order == "noise") {
        waited.start();
        while (waited.elapsed() < 10000) {
            std::fputs("still busy\n", stderr);
        }
        return 17;
    }

    QFile out(QDir(dir).filePath(QStringLiteral("out")));
    if (!out.open(QIODevice::WriteOnly)) {
        return 13;
    }
    char buffer[65536];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0) {
        if (out.write(buffer, static_cast<qint64>(got)) != static_cast<qint64>(got)) {
            return 14;
        }
    }
    return out.flush() ? 0 : 15;
}

/* INAPP-BATCH-SPLIT-C-GUI-1 r5 (adversary 09c50a6c A2): helpers of BatchWorkerPool.AChildDiesWithTheWindowThatStartedIt.
 * --batch-pool-holder <dir> plays the window: it starts one batch child through BatchWorkerPool (this executable
 * again), says HOLDING and waits to be killed. The child is the sleeper: it gets the pool's own arguments
 * (--batch --job ... --progress-json) with MLVAPP_TEST_BATCH_SLEEPER set, and only sleeps. */
static int run_batch_sleeper()
{
    const QByteArray mode = qgetenv("MLVAPP_TEST_BATCH_SLEEPER");
    if (mode == "env_exit" || mode == "env_hold") {
        const QByteArray gpu = qgetenv("MLVAPP_GPU_EXPORT");
        const QByteArray trusted = qgetenv("MLVAPP_GPU_EXPORT_TRUSTED");
        const QByteArray cvd = QJsonDocument(QJsonArray{QString::fromLocal8Bit(qgetenv("CUDA_VISIBLE_DEVICES"))}).toJson(QJsonDocument::Compact).mid(2).chopped(2); /* escaped for JSON */
        std::cout << "{\"event\":\"test_env\",\"gpuExport\":\"" << gpu.toStdString()
                  << "\",\"gpuTrusted\":\"" << trusted.toStdString()
                  << "\",\"cudaVisible\":\"" << cvd.toStdString() << "\"}" << std::endl;
        if (mode == "env_exit") {
            return 0;
        }
        QThread::sleep(120);
        return 0;
    }
    if (mode == "proof_ok") {
        const QStringList args = QCoreApplication::arguments();
        QString jobPath;
        for (int i = 1; i + 1 < args.size(); ++i) {
            if (args.at(i) == QStringLiteral("--job")) {
                jobPath = args.at(i + 1);
                break;
            }
        }
        QFile jf(jobPath);
        if (!jf.open(QIODevice::ReadOnly)) return 20;
        const QJsonDocument doc = QJsonDocument::fromJson(jf.readAll());
        const QJsonObject root = doc.object();
        const QString outDir = root.value(QStringLiteral("output")).toString();
        if (outDir.isEmpty()) return 21;
        const QJsonArray clips = root.value(QStringLiteral("clips")).toArray();
        const int fileBytes = qMax(64, qEnvironmentVariableIntValue("MLVAPP_TEST_PROOF_BYTES"));
        const bool isGpu = qgetenv("MLVAPP_GPU_EXPORT") == "1";
        for (const QJsonValue &cv : clips) {
            QString clipName;
            if (cv.isObject()) {
                clipName = cv.toObject().value(QStringLiteral("outputName")).toString();
                if (clipName.isEmpty())
                    clipName = QFileInfo(cv.toObject().value(QStringLiteral("path")).toString()).completeBaseName();
            } else if (cv.isString()) {
                clipName = QFileInfo(cv.toString()).completeBaseName();
            }
            if (clipName.isEmpty()) clipName = QStringLiteral("clip");
            const QString clipDir = QDir(outDir).filePath(clipName);
            QDir().mkpath(clipDir);
            for (int f = 1; f <= 2; ++f) {
                QFile dng(QDir(clipDir).filePath(QStringLiteral("%1_%2.dng").arg(clipName).arg(f, 6, 10, QLatin1Char('0'))));
                if (!dng.open(QIODevice::WriteOnly)) return 22;
                dng.write(QByteArray(fileBytes, static_cast<char>('A' + f)));
            }
            const std::string cname = clipName.toStdString();
            std::cout << "{\"event\":\"file\",\"clip\":\"" << cname << "\",\"frames\":2}" << std::endl;
            std::cout << "{\"event\":\"frame\",\"clip\":\"" << cname << "\",\"frame\":2,\"total\":2}" << std::endl;
            if (isGpu) {
                if (qgetenv("MLVAPP_TEST_PROOF_ZERO_GPU") == "1") {
                    std::cout << "{\"event\":\"gpu\",\"clip\":\"" << cname << "\",\"gpuFrames\":0,\"frames\":2}" << std::endl;
                    QThread::sleep(120);
                    return 0;
                }
                std::cout << "{\"event\":\"gpu\",\"clip\":\"" << cname << "\",\"gpuFrames\":2,\"frames\":2}" << std::endl;
            }
            std::cout << "{\"event\":\"done\",\"clip\":\"" << cname << "\",\"exported\":2,\"skipped\":0}" << std::endl;
        }
        return 0;
    }
    /* r6 (adversary b5b3d699 A3): "tree" stands for a rendered export. This child starts its own child (the encoder),
     * says its pid as a progress event, and sleeps; the encoder only sleeps. */
    if (mode == "tree") {
        qputenv("MLVAPP_TEST_BATCH_SLEEPER", "1");
        QProcess *encoder = new QProcess;
        encoder->start(QString::fromLocal8Bit(qgetenv("MLVAPP_TEST_BATCH_EXE")), QStringList() << QStringLiteral("--batch"));
        if (!encoder->waitForStarted(30000)) {
            return 10;
        }
        std::cout << "{\"event\":\"encoder\",\"pid\":" << encoder->processId() << "}" << std::endl;
    }
    QThread::sleep(120);
    return 0;
}

static int run_batch_pool_holder(const QString & dir)
{
    const QString job_file = QDir(dir).filePath(QStringLiteral("job.json"));
    {
        QFile file(job_file);
        if (!file.open(QIODevice::WriteOnly)) {
            return 8;
        }
        file.write("{}");
    }
    qputenv("MLVAPP_TEST_BATCH_SLEEPER", "1");
    BatchWorkerPool pool;
    QString error;
    if (!pool.start(QStringLiteral("held"), job_file, &error)) {
        std::cerr << "HOLD-FAILED:" << error.toStdString() << "\n";
        return 9;
    }
    std::cout << "HOLDING" << std::endl;
    QThread::sleep(120);
    return 0;
}

// test_playback_rgb16_to_rgb8.cpp
int run_playback_rgb16_to_rgb8_child(const std::string & mode);

static bool compare_against_golden(const QString & golden_path, std::string * error_message)
{
    QFile golden_file(golden_path);
    if (!golden_file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error_message) {
            *error_message = "Could not open golden artifact file: " + golden_path.toStdString();
        }
        return false;
    }

    QJsonParseError parse_error;
    const QJsonDocument document = QJsonDocument::fromJson(golden_file.readAll(), &parse_error);
    if (parse_error.error != QJsonParseError::NoError || !document.isObject()) {
        if (error_message) {
            *error_message = "Could not parse golden artifact file: " + golden_path.toStdString();
        }
        return false;
    }

    std::map<std::string, std::string> expected;
    const QJsonObject object = document.object();
    for (auto it = object.begin(); it != object.end(); ++it) {
        expected.emplace(it.key().toStdString(), it.value().toString().toStdString());
    }

    if (expected != test_artifacts::all()) {
        if (error_message) {
            *error_message = "Golden artifact mismatch: " + golden_path.toStdString();
        }
        return false;
    }
    return true;
}

class PlaybackSettingsSnapshot
{
public:
    static int & constructed()
    {
        static int count = 0;
        return count;
    }

    PlaybackSettingsSnapshot()
    {
        ++constructed();
        QSettings set( QSettings::UserScope,
                       PlaybackQualitySettings::kOrganization(),
                       PlaybackQualitySettings::kApplication() );
        set.beginGroup(QStringLiteral("Playback"));
        const QStringList keys = set.allKeys();
        for (const QString & key : keys) {
            m_values.insert(key, set.value(key));
        }
        set.endGroup();
    }

    ~PlaybackSettingsSnapshot()
    {
        QSettings set( QSettings::UserScope,
                       PlaybackQualitySettings::kOrganization(),
                       PlaybackQualitySettings::kApplication() );
        set.beginGroup(QStringLiteral("Playback"));
        set.remove(QString());
        for (auto it = m_values.constBegin(); it != m_values.constEnd(); ++it) {
            set.setValue(it.key(), it.value());
        }
        set.endGroup();
        set.sync();
    }

private:
    QMap<QString, QVariant> m_values;
};

// A helper mode is always the first argument. Anywhere else the same text is the value of a suite option (--hash-output <file>).
std::string console_helper_mode(int argc, char ** argv)
{
    return argc > 1 ? argv[1] : "";
}

int main(int argc, char ** argv)
{
    // Read before QCoreApplication: it removes its own options (-qmljsdebugger=...) from argv, which moves a later argument to the front.
    const std::string helper = console_helper_mode(argc, argv);
    const bool helper_has_value = argc > 2;
    const std::string helper_value = helper_has_value ? argv[2] : "";

    test_runtime::force_single_threaded_pipeline();
    QCoreApplication app(argc, argv);

    if (helper == "--pipeline-noisy-helper") {
        return run_noisy_pipeline_helper();
    }
    if (helper == "--pipeline-match-helper") {
        return run_pipeline_match_helper();
    }
    if (helper == "--pipeline-gated-reader" && helper_has_value) {
        return run_pipeline_gated_reader(QString::fromLocal8Bit(helper_value.c_str()));
    }
    if (helper == "--batch-pool-holder" && helper_has_value) {
        return run_batch_pool_holder(QString::fromLocal8Bit(helper_value.c_str()));
    }
    if (helper == "--batch" && qEnvironmentVariableIsSet("MLVAPP_TEST_BATCH_SLEEPER")) {
        return run_batch_sleeper();
    }
    if (helper == "--rgb16to8-child") {
        const int code = run_playback_rgb16_to_rgb8_child(helper_value);
        std::cout << "RGB16TO8_CHILD mode=" << helper_value << " exit=" << code
                  << " settings_snapshots=" << PlaybackSettingsSnapshot::constructed() << std::endl;
        return code;
    }

    // Every mode that starts this executable again must return above: the destructor writes the user's settings back.
    PlaybackSettingsSnapshot playback_settings_snapshot;

    std::string hash_output_path;
    std::string test_filter;
    QString golden_input_path;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--hash-output" && (index + 1) < argc) {
            hash_output_path = argv[++index];
        } else if (argument == "--check-golden") {
            if ((index + 1) < argc && std::string(argv[index + 1]).rfind("--", 0) != 0) {
                golden_input_path = QString::fromLocal8Bit(argv[++index]);
            } else {
                golden_input_path = repo_file_path(QStringLiteral("tests/fixtures/golden/hashes.json"));
            }
        } else if (argument == "--gtest_filter" && (index + 1) < argc) {
            test_filter = argv[++index];
        } else if (argument.rfind("--gtest_filter=", 0) == 0) {
            test_filter = argument.substr(std::string("--gtest_filter=").size());
        }
    }

    if (!test_filter.empty()) {
        minitest::set_filter(test_filter);
    }

    const int failed = minitest::run_all();

    if (!hash_output_path.empty()) {
        std::string error_message;
        if (!test_artifacts::write_json(hash_output_path, &error_message)) {
            std::cerr << "[ERROR] " << error_message << "\n";
            return 2;
        }
    }

    if (!golden_input_path.isEmpty()) {
        std::string error_message;
        if (!compare_against_golden(golden_input_path, &error_message)) {
            std::cerr << "[ERROR] " << error_message << "\n";
            return 3;
        }
    }

    return failed == 0 ? 0 : 1;
}
