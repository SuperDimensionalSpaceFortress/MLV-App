#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../common/settings_store.h"
#include "../common/test_artifacts.h"
#include "../common/test_runtime.h"
#include "../../platform/qt/BatchWorkerPool.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QThread>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStringList>

#include <functional>
#include <iostream>
#include <map>
#include <string>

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
// test_settings_store.cpp
int run_settings_store_child(const std::string & mode);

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

// A helper mode is always the first argument. Anywhere else the same text is the value of a suite option (--hash-output <file>).
std::string console_helper_mode(int argc, char ** argv)
{
    return argc > 1 ? argv[1] : "";
}

// The helper that a mode names, or none: then this is a run of the tests.
static std::function<int()> find_helper(const std::string & mode, bool has_value, const std::string & value)
{
    if (mode == "--pipeline-noisy-helper") {
        return run_noisy_pipeline_helper;
    }
    if (mode == "--pipeline-match-helper") {
        return run_pipeline_match_helper;
    }
    if (mode == "--batch-pool-holder" && has_value) {
        return [value] { return run_batch_pool_holder(QString::fromLocal8Bit(value.c_str())); };
    }
    if (mode == "--batch" && qEnvironmentVariableIsSet("MLVAPP_TEST_BATCH_SLEEPER")) {
        return run_batch_sleeper;
    }
    if (mode == "--rgb16to8-child") {
        return [value] {
            const int code = run_playback_rgb16_to_rgb8_child(value);
            std::cout << "RGB16TO8_CHILD mode=" << value << " exit=" << code
                      << " real_store_opens=" << settings_store::real_store_opens() << std::endl;
            return code;
        };
    }
    if (mode == "--settings-store-child") {
        return [value] { return run_settings_store_child(value); };
    }
    return nullptr;
}

struct SuiteOptions
{
    minitest::SelectionOptions selection;
    std::string hash_output_path;
    QString golden_input_path;
};

static SuiteOptions read_suite_options(int argc, char ** argv)
{
    SuiteOptions options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (minitest::take_selection_option(argc, argv, &index, &options.selection)) {
            continue;
        }
        if (argument == "--hash-output" && (index + 1) < argc) {
            options.hash_output_path = argv[++index];
        } else if (argument == "--check-golden") {
            if ((index + 1) < argc && std::string(argv[index + 1]).rfind("--", 0) != 0) {
                options.golden_input_path = QString::fromLocal8Bit(argv[++index]);
            } else {
                options.golden_input_path = repo_file_path(QStringLiteral("tests/fixtures/golden/hashes.json"));
            }
        }
    }
    return options;
}

static int run_suite(const SuiteOptions & options)
{
    const int failed = minitest::run_all();
    const std::string store_complaint = settings_store::guard_complaint();
    std::cout << "[SETTINGS_STORE] real_store_opens=" << settings_store::real_store_opens()
              << " guard=" << (store_complaint.empty() ? "ok" : store_complaint) << "\n";

    if (!options.hash_output_path.empty()) {
        std::string error_message;
        if (!test_artifacts::write_json(options.hash_output_path, &error_message)) {
            std::cerr << "[ERROR] " << error_message << "\n";
            return 2;
        }
    }

    if (!options.golden_input_path.isEmpty()) {
        std::string error_message;
        if (!compare_against_golden(options.golden_input_path, &error_message)) {
            std::cerr << "[ERROR] " << error_message << "\n";
            return 3;
        }
    }

    return failed == 0 ? 0 : 1;
}

// The tests empty and write the app's settings. Each run, a helper mode too, does that in a store of its own, so the saved
// settings of the user are never opened (tests/common/settings_store.h). Only what opens no settings stands in front of that
// store: a wrong test selection is refused there, so a refused run makes no store.
int main(int argc, char ** argv)
{
    int code = 0;
    {
        // Read before QCoreApplication: it removes its own options (-qmljsdebugger=...) from argv, which moves a later argument to the front.
        const std::string mode = console_helper_mode(argc, argv);
        const bool has_value = argc > 2;
        const std::string value = has_value ? argv[2] : "";

        test_runtime::force_single_threaded_pipeline();
        QCoreApplication app(argc, argv);

        const std::function<int()> helper = find_helper(mode, has_value, value);
        SuiteOptions options;
        if (!helper) {
            options = read_suite_options(argc, argv);
            minitest::apply_filter(options.selection.filter());
            const int selection_exit = minitest::check_selection(options.selection);
            if (selection_exit != 0) {
                return selection_exit;
            }
        }

        std::string error;
        if (!settings_store::take_own_store(&error)) {
            std::cerr << "[ERROR] SETTINGS_STORE REFUSED: " << error << std::endl;
            return settings_store::kRefusedExitCode;
        }
        code = helper ? helper() : run_suite(options);
        // The Qt application ends here, before the store: it waits for the threads of its pool, which may still use the settings.
    }
    return settings_store::finish(code);
}
