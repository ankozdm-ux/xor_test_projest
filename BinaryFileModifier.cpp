/**
 * @file BinaryFileModifier.cpp
 * @brief XOR-модификация файлов по маске с фоновой обработкой, паузой и прогрессом.
 */

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMutex>
#include <QMutexLocker>
#include <QObject>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSpinBox>
#include <QTextEdit>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QWaitCondition>
#include <QWidget>

namespace {

const qint64 kChunkSize = 4 * 1024 * 1024;

enum class DuplicatePolicy
{
    Overwrite,
    Counter
};

enum class RunMode
{
    Once,
    Timer
};

struct AppSettings
{
    QStringList masks;
    bool deleteSource = false;
    QString outputDir;
    QString inputDir;
    DuplicatePolicy duplicatePolicy = DuplicatePolicy::Overwrite;
    RunMode runMode = RunMode::Once;
    int pollIntervalSec = 5;
    QByteArray xorKey;
};

QString settingsPath()
{
    return QCoreApplication::applicationDirPath() + QStringLiteral("/settings.ini");
}

QStringList splitMasks(const QString& text)
{
    QStringList result;
    const QStringList parts = text.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (QString part : parts)
    {
        part = part.trimmed();
        if (!part.isEmpty())
        {
            result.append(part);
        }
    }
    return result;
}

bool parseHexKey(const QString& text, QByteArray* key, QString* error)
{
    QString hex = text.trimmed();
    hex.remove(QLatin1Char(' '));
    if (hex.size() != 16)
    {
        if (error)
        {
            *error = QStringLiteral("Ключ XOR: нужно ровно 16 hex-символов (8 байт).");
        }
        return false;
    }

    QByteArray bytes;
    bytes.reserve(8);
    for (int i = 0; i < 16; i += 2)
    {
        bool ok = false;
        const int value = hex.mid(i, 2).toInt(&ok, 16);
        if (!ok)
        {
            if (error)
            {
                *error = QStringLiteral("Ключ XOR содержит недопустимые символы.");
            }
            return false;
        }
        bytes.append(static_cast<char>(value));
    }

    *key = bytes;
    return true;
}

bool fileMatchesMasks(const QString& fileName, const QStringList& masks)
{
    for (const QString& mask : masks)
    {
        const QString pattern = QRegularExpression::wildcardToRegularExpression(mask);
        QRegularExpression re(pattern, QRegularExpression::CaseInsensitiveOption);
        if (re.match(fileName).hasMatch())
        {
            return true;
        }
    }
    return false;
}

QString makeUniqueOutputPath(const QString& outputDir,
                             const QString& baseName,
                             DuplicatePolicy policy)
{
    const QString first = outputDir + QLatin1Char('/') + baseName;
    if (policy == DuplicatePolicy::Overwrite || !QFile::exists(first))
    {
        return first;
    }

    const QFileInfo info(baseName);
    const QString stem = info.completeBaseName();
    const QString suffix = info.suffix().isEmpty()
        ? QString()
        : QStringLiteral(".") + info.suffix();

    for (int counter = 1; counter < 100000; ++counter)
    {
        const QString candidate = outputDir + QLatin1Char('/')
            + stem + QLatin1Char('_') + QString::number(counter) + suffix;
        if (!QFile::exists(candidate))
        {
            return candidate;
        }
    }

    return first;
}

void xorBuffer(char* data, qint64 size, qint64 globalOffset, const QByteArray& key)
{
    if (key.size() != 8 || size <= 0)
    {
        return;
    }

    const unsigned char* k = reinterpret_cast<const unsigned char*>(key.constData());
    for (qint64 i = 0; i < size; ++i)
    {
        const int keyIndex = static_cast<int>((globalOffset + i) % 8);
        data[i] = static_cast<char>(static_cast<unsigned char>(data[i]) ^ k[keyIndex]);
    }
}

} // namespace

class FileWorker : public QObject
{
    Q_OBJECT

public:
    explicit FileWorker(QObject* parent = nullptr)
        : QObject(parent)
    {
    }

    void setSettings(const AppSettings& settings)
    {
        QMutexLocker lock(&m_mutex);
        m_settings = settings;
    }

public slots:
    void startWork()
    {
        {
            QMutexLocker lock(&m_mutex);
            if (m_busy)
            {
                return;
            }
            m_busy = true;
            m_stopRequested = false;
            m_paused = false;
            m_resumeFile.clear();
            m_resumeOutputFile.clear();
            m_resumePosition = 0;
        }

        emit statusChanged(QStringLiteral("Запуск обработки..."));

        if (m_settings.runMode == RunMode::Timer)
        {
            if (!m_pollTimer)
            {
                m_pollTimer = new QTimer(this);
                m_pollTimer->setSingleShot(false);
                connect(m_pollTimer, &QTimer::timeout, this, &FileWorker::scanAndProcess);
            }
            m_pollTimer->start(m_settings.pollIntervalSec * 1000);
            scanAndProcess();
        }
        else
        {
            scanAndProcess();
            finishWork(QStringLiteral("Разовая обработка завершена."));
        }
    }

    void pauseWork()
    {
        QMutexLocker lock(&m_mutex);
        m_paused = true;
        emit statusChanged(QStringLiteral("Пауза..."));
    }

    void resumeWork()
    {
        QMutexLocker lock(&m_mutex);
        m_paused = false;
        m_pauseCondition.wakeAll();
        emit statusChanged(QStringLiteral("Возобновление..."));
    }

    void requestShutdown()
    {
        QMutexLocker lock(&m_mutex);
        m_stopRequested = true;
        m_paused = false;
        m_pauseCondition.wakeAll();
        if (m_pollTimer)
        {
            m_pollTimer->stop();
        }
    }

signals:
    void progressUpdated(int percent, const QString& fileName, qint64 done, qint64 total);
    void statusChanged(const QString& status);
    void logLine(const QString& line);
    void workFinished();

private slots:
    void scanAndProcess()
    {
        if (shouldStop())
        {
            finishWork(QStringLiteral("Остановлено."));
            return;
        }

        const QStringList files = collectInputFiles();
        if (files.isEmpty())
        {
            if (m_settings.runMode == RunMode::Once)
            {
                emit logLine(QStringLiteral("Файлы по маске не найдены."));
            }
            return;
        }

        for (const QString& inputPath : files)
        {
            if (shouldStop())
            {
                break;
            }

            if (!processFile(inputPath))
            {
                if (shouldStop())
                {
                    break;
                }
            }
        }

        if (m_settings.runMode == RunMode::Once || shouldStop())
        {
            finishWork(shouldStop()
                ? QStringLiteral("Остановлено.")
                : QStringLiteral("Разовая обработка завершена."));
        }
    }

private:
    bool shouldStop()
    {
        QMutexLocker lock(&m_mutex);
        return m_stopRequested;
    }

    void waitIfPaused()
    {
        QMutexLocker lock(&m_mutex);
        while (m_paused && !m_stopRequested)
        {
            m_pauseCondition.wait(&m_mutex);
        }
    }

    void finishWork(const QString& status)
    {
        if (m_pollTimer)
        {
            m_pollTimer->stop();
        }

        {
            QMutexLocker lock(&m_mutex);
            m_busy = false;
            m_resumeFile.clear();
            m_resumeOutputFile.clear();
            m_resumePosition = 0;
        }

        emit progressUpdated(0, QString(), 0, 0);
        emit statusChanged(status);
        emit workFinished();
    }

    QStringList collectInputFiles() const
    {
        QStringList result;
        QDir dir(m_settings.inputDir);
        if (!dir.exists())
        {
            return result;
        }

        const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Readable, QDir::Name);
        for (const QFileInfo& info : entries)
        {
            if (fileMatchesMasks(info.fileName(), m_settings.masks))
            {
                result.append(info.absoluteFilePath());
            }
        }
        return result;
    }

    bool processFile(const QString& inputPath)
    {
        QFileInfo inputInfo(inputPath);

        qint64 startPosition = 0;
        QString outputPath;
        {
            QMutexLocker lock(&m_mutex);
            if (!m_resumeFile.isEmpty() && m_resumeFile == inputPath)
            {
                startPosition = m_resumePosition;
                outputPath = m_resumeOutputFile;
            }
            else if (!m_resumeFile.isEmpty())
            {
                return true;
            }
        }

        if (outputPath.isEmpty())
        {
            outputPath = makeUniqueOutputPath(
                m_settings.outputDir,
                inputInfo.fileName(),
                m_settings.duplicatePolicy);
        }

        QFile input(inputPath);
        if (!input.open(QIODevice::ReadOnly))
        {
            emit logLine(QStringLiteral("Не удалось открыть: %1").arg(inputPath));
            return false;
        }

        const qint64 totalSize = input.size();
        if (startPosition > 0)
        {
            if (!input.seek(startPosition))
            {
                emit logLine(QStringLiteral("Не удалось продолжить с позиции %1: %2")
                                 .arg(startPosition)
                                 .arg(inputPath));
                return false;
            }
        }

        QIODevice::OpenMode outMode = QIODevice::WriteOnly;
        if (startPosition > 0)
        {
            outMode |= QIODevice::Append;
        }
        else if (m_settings.duplicatePolicy == DuplicatePolicy::Overwrite)
        {
            outMode |= QIODevice::Truncate;
        }

        QFile output(outputPath);
        if (!output.open(outMode))
        {
            emit logLine(QStringLiteral("Не удалось создать: %1").arg(outputPath));
            return false;
        }

        emit statusChanged(QStringLiteral("Обработка: %1").arg(inputInfo.fileName()));
        emit logLine(QStringLiteral("Старт: %1 -> %2").arg(inputPath, outputPath));

        QByteArray buffer;
        buffer.resize(static_cast<int>(kChunkSize));
        qint64 position = startPosition;

        while (!input.atEnd())
        {
            waitIfPaused();
            if (shouldStop())
            {
                QMutexLocker lock(&m_mutex);
                m_resumeFile = inputPath;
                m_resumeOutputFile = outputPath;
                m_resumePosition = position;
                emit logLine(QStringLiteral("Прервано на позиции %1: %2").arg(position).arg(inputPath));
                return false;
            }

            const qint64 readBytes = input.read(buffer.data(), kChunkSize);
            if (readBytes <= 0)
            {
                break;
            }

            xorBuffer(buffer.data(), readBytes, position, m_settings.xorKey);
            const qint64 written = output.write(buffer.constData(), readBytes);
            if (written != readBytes)
            {
                emit logLine(QStringLiteral("Ошибка записи: %1").arg(outputPath));
                return false;
            }

            position += readBytes;
            const int percent = totalSize > 0
                ? static_cast<int>((position * 100) / totalSize)
                : 100;
            emit progressUpdated(percent, inputInfo.fileName(), position, totalSize);
        }

        output.close();
        input.close();

        {
            QMutexLocker lock(&m_mutex);
            if (m_resumeFile == inputPath)
            {
                m_resumeFile.clear();
                m_resumeOutputFile.clear();
                m_resumePosition = 0;
            }
        }

        if (m_settings.deleteSource)
        {
            if (QFile::remove(inputPath))
            {
                emit logLine(QStringLiteral("Удалён исходный файл: %1").arg(inputPath));
            }
            else
            {
                emit logLine(QStringLiteral("Не удалось удалить: %1").arg(inputPath));
            }
        }

        emit logLine(QStringLiteral("Готово: %1").arg(inputInfo.fileName()));
        return true;
    }

    AppSettings m_settings;
    QTimer* m_pollTimer = nullptr;

    QMutex m_mutex;
    QWaitCondition m_pauseCondition;
    bool m_busy = false;
    bool m_paused = false;
    bool m_stopRequested = false;
    QString m_resumeFile;
    QString m_resumeOutputFile;
    qint64 m_resumePosition = 0;
};

class MainWindow : public QWidget
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr)
        : QWidget(parent)
    {
        setWindowTitle(QStringLiteral("Binary File XOR Modifier"));
        resize(900, 700);

        m_maskEdit = new QLineEdit(QStringLiteral("*.txt,*.bin"));
        m_deleteSourceCheck = new QCheckBox(QStringLiteral("Удалять входные файлы после обработки"));
        m_outputDirEdit = new QLineEdit();
        m_inputDirEdit = new QLineEdit();
        m_duplicateCombo = new QComboBox();
        m_duplicateCombo->addItem(QStringLiteral("Перезапись"), static_cast<int>(DuplicatePolicy::Overwrite));
        m_duplicateCombo->addItem(QStringLiteral("Счётчик к имени"), static_cast<int>(DuplicatePolicy::Counter));

        m_onceRadio = new QRadioButton(QStringLiteral("Разовый запуск"));
        m_timerRadio = new QRadioButton(QStringLiteral("Работа по таймеру"));
        m_onceRadio->setChecked(true);

        m_pollSpin = new QSpinBox();
        m_pollSpin->setRange(1, 3600);
        m_pollSpin->setValue(5);
        m_pollSpin->setSuffix(QStringLiteral(" сек"));

        m_keyEdit = new QLineEdit(QStringLiteral("1234567890ABCDEF"));
        m_keyEdit->setMaxLength(16);

        m_startButton = new QPushButton(QStringLiteral("Старт"));
        m_pauseButton = new QPushButton(QStringLiteral("Пауза"));
        m_resumeButton = new QPushButton(QStringLiteral("Продолжить"));
        m_stopButton = new QPushButton(QStringLiteral("Остановить"));

        m_progressBar = new QProgressBar();
        m_statusLabel = new QLabel(QStringLiteral("Готов к работе"));
        m_logView = new QTextEdit();
        m_logView->setReadOnly(true);

        QPushButton* browseInput = new QPushButton(QStringLiteral("..."));
        QPushButton* browseOutput = new QPushButton(QStringLiteral("..."));
        browseInput->setFixedWidth(36);
        browseOutput->setFixedWidth(36);

        QHBoxLayout* inputRow = new QHBoxLayout();
        inputRow->addWidget(m_inputDirEdit, 1);
        inputRow->addWidget(browseInput);

        QHBoxLayout* outputRow = new QHBoxLayout();
        outputRow->addWidget(m_outputDirEdit, 1);
        outputRow->addWidget(browseOutput);

        QHBoxLayout* modeRow = new QHBoxLayout();
        modeRow->addWidget(m_onceRadio);
        modeRow->addWidget(m_timerRadio);
        modeRow->addStretch();

        QFormLayout* form = new QFormLayout();
        form->addRow(QStringLiteral("Маска файлов"), m_maskEdit);
        form->addRow(QString(), m_deleteSourceCheck);
        form->addRow(QStringLiteral("Каталог поиска"), inputRow);
        form->addRow(QStringLiteral("Каталог сохранения"), outputRow);
        form->addRow(QStringLiteral("Повтор имени"), m_duplicateCombo);
        form->addRow(QStringLiteral("Режим"), modeRow);
        form->addRow(QStringLiteral("Период опроса"), m_pollSpin);
        form->addRow(QStringLiteral("XOR ключ (hex)"), m_keyEdit);

        QHBoxLayout* buttons = new QHBoxLayout();
        buttons->addWidget(m_startButton);
        buttons->addWidget(m_pauseButton);
        buttons->addWidget(m_resumeButton);
        buttons->addWidget(m_stopButton);

        QVBoxLayout* root = new QVBoxLayout(this);
        root->addLayout(form);
        root->addLayout(buttons);
        root->addWidget(m_progressBar);
        root->addWidget(m_statusLabel);
        root->addWidget(new QLabel(QStringLiteral("Журнал:")));
        root->addWidget(m_logView, 1);

        m_worker = new FileWorker();
        m_worker->moveToThread(&m_workerThread);
        connect(&m_workerThread, &QThread::finished, m_worker, &QObject::deleteLater);

        connect(m_worker, &FileWorker::progressUpdated, this, &MainWindow::onProgress);
        connect(m_worker, &FileWorker::statusChanged, this, &MainWindow::onStatus);
        connect(m_worker, &FileWorker::logLine, this, &MainWindow::onLog);
        connect(m_worker, &FileWorker::workFinished, this, &MainWindow::onWorkFinished);

        connect(m_startButton, &QPushButton::clicked, this, &MainWindow::onStart);
        connect(m_pauseButton, &QPushButton::clicked, m_worker, &FileWorker::pauseWork);
        connect(m_resumeButton, &QPushButton::clicked, m_worker, &FileWorker::resumeWork);
        connect(m_stopButton, &QPushButton::clicked, m_worker, &FileWorker::requestShutdown);

        connect(browseInput, &QPushButton::clicked, this, [this]() { browseDirectory(m_inputDirEdit); });
        connect(browseOutput, &QPushButton::clicked, this, [this]() { browseDirectory(m_outputDirEdit); });

        connect(m_timerRadio, &QRadioButton::toggled, m_pollSpin, &QSpinBox::setEnabled);

        m_workerThread.start();
        loadSettings();
        setUiEnabled(true, false);
    }

    ~MainWindow() override
    {
        shutdownWorker();
    }

protected:
    void closeEvent(QCloseEvent* event) override
    {
        shutdownWorker();
        event->accept();
    }

private slots:
    void onStart()
    {
        AppSettings settings;
        QString error;
        if (!collectSettings(&settings, &error))
        {
            QMessageBox::warning(this, QStringLiteral("Настройки"), error);
            return;
        }

        QDir().mkpath(settings.outputDir);
        saveSettings();
        m_worker->setSettings(settings);
        setUiEnabled(false, true);
        QMetaObject::invokeMethod(m_worker, "startWork", Qt::QueuedConnection);
    }

    void onProgress(int percent, const QString& fileName, qint64 done, qint64 total)
    {
        m_progressBar->setValue(percent);
        if (!fileName.isEmpty() && total > 0)
        {
            m_statusLabel->setText(QStringLiteral("%1: %2 / %3 байт (%4%)")
                                       .arg(fileName)
                                       .arg(done)
                                       .arg(total)
                                       .arg(percent));
        }
    }

    void onStatus(const QString& status)
    {
        if (m_progressBar->value() == 0 || status.contains(QStringLiteral("Пауза"))
            || status.contains(QStringLiteral("Останов")) || status.contains(QStringLiteral("заверш")))
        {
            m_statusLabel->setText(status);
        }
    }

    void onLog(const QString& line)
    {
        m_logView->append(line);
    }

    void onWorkFinished()
    {
        setUiEnabled(true, false);
        m_progressBar->setValue(0);
    }

private:
    bool collectSettings(AppSettings* settings, QString* error) const
    {
        settings->masks = splitMasks(m_maskEdit->text());
        if (settings->masks.isEmpty())
        {
            *error = QStringLiteral("Укажите хотя бы одну маску файлов.");
            return false;
        }

        settings->deleteSource = m_deleteSourceCheck->isChecked();
        settings->inputDir = m_inputDirEdit->text().trimmed();
        settings->outputDir = m_outputDirEdit->text().trimmed();

        if (settings->inputDir.isEmpty() || !QDir(settings->inputDir).exists())
        {
            *error = QStringLiteral("Укажите существующий каталог поиска.");
            return false;
        }
        if (settings->outputDir.isEmpty())
        {
            *error = QStringLiteral("Укажите каталог сохранения.");
            return false;
        }

        settings->duplicatePolicy = static_cast<DuplicatePolicy>(
            m_duplicateCombo->currentData().toInt());
        settings->runMode = m_timerRadio->isChecked() ? RunMode::Timer : RunMode::Once;
        settings->pollIntervalSec = m_pollSpin->value();

        if (!parseHexKey(m_keyEdit->text(), &settings->xorKey, error))
        {
            return false;
        }

        return true;
    }

    void browseDirectory(QLineEdit* target)
    {
        const QString dir = QFileDialog::getExistingDirectory(
            this,
            QStringLiteral("Выбор каталога"),
            target->text());
        if (!dir.isEmpty())
        {
            target->setText(dir);
        }
    }

    void setUiEnabled(bool idle, bool running)
    {
        m_maskEdit->setEnabled(idle);
        m_deleteSourceCheck->setEnabled(idle);
        m_inputDirEdit->setEnabled(idle);
        m_outputDirEdit->setEnabled(idle);
        m_duplicateCombo->setEnabled(idle);
        m_onceRadio->setEnabled(idle);
        m_timerRadio->setEnabled(idle);
        m_pollSpin->setEnabled(idle && m_timerRadio->isChecked());
        m_keyEdit->setEnabled(idle);

        m_startButton->setEnabled(idle);
        m_pauseButton->setEnabled(running);
        m_resumeButton->setEnabled(running);
        m_stopButton->setEnabled(running);
    }

    void loadSettings()
    {
        QSettings settings(settingsPath(), QSettings::IniFormat);
        m_maskEdit->setText(settings.value(QStringLiteral("mask"), QStringLiteral("*.txt,*.bin")).toString());
        m_deleteSourceCheck->setChecked(settings.value(QStringLiteral("deleteSource"), false).toBool());
        m_inputDirEdit->setText(settings.value(QStringLiteral("inputDir")).toString());
        m_outputDirEdit->setText(settings.value(QStringLiteral("outputDir")).toString());
        m_duplicateCombo->setCurrentIndex(settings.value(QStringLiteral("duplicatePolicy"), 0).toInt());
        m_pollSpin->setValue(settings.value(QStringLiteral("pollInterval"), 5).toInt());
        m_keyEdit->setText(settings.value(QStringLiteral("xorKey"), QStringLiteral("1234567890ABCDEF")).toString());

        const int runMode = settings.value(QStringLiteral("runMode"), 0).toInt();
        if (runMode == 1)
        {
            m_timerRadio->setChecked(true);
        }
        else
        {
            m_onceRadio->setChecked(true);
        }
    }

    void saveSettings()
    {
        QSettings settings(settingsPath(), QSettings::IniFormat);
        settings.setValue(QStringLiteral("mask"), m_maskEdit->text());
        settings.setValue(QStringLiteral("deleteSource"), m_deleteSourceCheck->isChecked());
        settings.setValue(QStringLiteral("inputDir"), m_inputDirEdit->text());
        settings.setValue(QStringLiteral("outputDir"), m_outputDirEdit->text());
        settings.setValue(QStringLiteral("duplicatePolicy"), m_duplicateCombo->currentIndex());
        settings.setValue(QStringLiteral("pollInterval"), m_pollSpin->value());
        settings.setValue(QStringLiteral("xorKey"), m_keyEdit->text());
        settings.setValue(QStringLiteral("runMode"), m_timerRadio->isChecked() ? 1 : 0);
    }

    void shutdownWorker()
    {
        if (!m_workerThread.isRunning())
        {
            return;
        }

        m_worker->requestShutdown();
        m_workerThread.quit();
        m_workerThread.wait(30000);
    }

    QLineEdit* m_maskEdit = nullptr;
    QCheckBox* m_deleteSourceCheck = nullptr;
    QLineEdit* m_outputDirEdit = nullptr;
    QLineEdit* m_inputDirEdit = nullptr;
    QComboBox* m_duplicateCombo = nullptr;
    QRadioButton* m_onceRadio = nullptr;
    QRadioButton* m_timerRadio = nullptr;
    QSpinBox* m_pollSpin = nullptr;
    QLineEdit* m_keyEdit = nullptr;

    QPushButton* m_startButton = nullptr;
    QPushButton* m_pauseButton = nullptr;
    QPushButton* m_resumeButton = nullptr;
    QPushButton* m_stopButton = nullptr;

    QProgressBar* m_progressBar = nullptr;
    QLabel* m_statusLabel = nullptr;
    QTextEdit* m_logView = nullptr;

    QThread m_workerThread;
    FileWorker* m_worker = nullptr;
};

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("BinaryFileModifier"));

    MainWindow window;
    window.show();

    return app.exec();
}

#include "BinaryFileModifier.moc"
