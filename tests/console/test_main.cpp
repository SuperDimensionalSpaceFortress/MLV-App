#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/test_artifacts.h"
#include "../common/test_runtime.h"
#include "../../platform/qt/PlaybackQualityPolicy.h"
#include "../../platform/qt/BatchWorkerPool.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QThread>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QSettings>
#include <QStringList>
#include <QVariant>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <thread>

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

/* EXPORT-PIPELINE-CANCEL-KILL-FIRST-1: the stages of the cancel rows in test_export_process.cpp. Neither ends on the polite end of
 * a cancel (SIGTERM on Unix; a console program gets no WM_CLOSE on Windows). Each says its process id in a file, which appears
 * whole and only once the helper is ready, and none lives longer than 60 s. */
static bool write_file_at_once(const QString & path, const QByteArray & text)
{
    const QString temporary = path + QStringLiteral(".tmp");
    QFile file(temporary);
    if (!file.open(QIODevice::WriteOnly) || file.write(text) != text.size()) {
        return false;
    }
    file.close();
    return file.error() == QFileDevice::NoError && QFile::rename(temporary, path);
}

static void ignore_polite_end()
{
#ifndef Q_OS_WIN
    std::signal(SIGTERM, SIG_IGN);
#endif
}

/* It first leaves 9000 bytes on its error output, more than the 8192 that the pipeline keeps of it. */
static int run_pipeline_stubborn_helper(const QString & id_file)
{
    ignore_polite_end();
    const std::string noise(9000, 'x');
    if (std::fwrite(noise.data(), 1, noise.size(), stderr) != noise.size() || std::fflush(stderr) != 0) {
        return 14;
    }
    if (!write_file_at_once(id_file, QByteArray::number(QCoreApplication::applicationPid()))) {
        return 11;
    }
    QThread::sleep(60);
    return 0;
}

/* Its process id goes to FILE.pid, because FILE itself is the marker that says it read its input to the end. The 600 ms before it
 * stand for an encoder that finishes its file: a stage that gets less than that of its own after the end of its input leaves none. */
static int run_pipeline_eof_marker_helper(const QString & marker_file)
{
    ignore_polite_end();
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        std::_Exit(12);
    }).detach();
    if (!write_file_at_once(marker_file + QStringLiteral(".pid"), QByteArray::number(QCoreApplication::applicationPid()))) {
        return 11;
    }
    char buffer[4096];
    while (std::fread(buffer, 1, sizeof(buffer), stdin) > 0) {
    }
    QThread::msleep(600);
    return write_file_at_once(marker_file, QByteArrayLiteral("EOF")) ? 0 : 13;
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
    if (helper == "--pipeline-stubborn-helper" && helper_has_value) {
        return run_pipeline_stubborn_helper(QString::fromLocal8Bit(helper_value.c_str()));
    }
    if (helper == "--pipeline-eof-marker-helper" && helper_has_value) {
        return run_pipeline_eof_marker_helper(QString::fromLocal8Bit(helper_value.c_str()));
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
