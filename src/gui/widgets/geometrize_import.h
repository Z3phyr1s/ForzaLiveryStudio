#pragma once

#include "layer.h"

#include <QColor>
#include <QDialog>
#include <QImage>
#include <QProcess>
#include <QSize>
#include <QString>
#include <QTemporaryDir>
#include <QVector>

#include <array>
#include <atomic>
#include <memory>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QThread;
class QTimer;

namespace gui {

class ZoomablePreviewView;
struct PreviewSyncState;

struct GeometrizeShape {
    quint16 shapeId = 102;
    double cx = 0.0;
    double cy = 0.0;
    double rx = 1.0;
    double ry = 1.0;
    double halfW = 0.0; // 0 = auto lookup by shapeId
    double halfH = 0.0;
    double thetaDeg = 0.0;
    double skew = 0.0;
    std::array<quint8, 4> colorBgra = {255, 255, 255, 255}; // BGRA
    bool isBackground = false;
};

struct GeometrizeImportData {
    QSize imageSize;
    QVector<GeometrizeShape> shapes;
    int uniqueShapesUsed = 0;
};

QString defaultGeometrizeExecutablePath();
bool parseGeometrizeJson(const QByteArray &jsonBytes,
                         GeometrizeImportData *outData,
                         QString *error = nullptr,
                         const QSize &fallbackSize = {});
bool parseGeometrizeJsonFile(const QString &path,
                             GeometrizeImportData *outData,
                             QString *error = nullptr,
                             const QSize &fallbackSize = {});
fls::Matrix3 geometrizeShapeWorldMatrix(const GeometrizeShape &shape,
                                        const QSize &sourceImageSize,
                                        const fls::Matrix3 &imageLocalToWorld,
                                        const QSizeF &targetLocalSize);
std::unique_ptr<fls::scene::Group> buildGeometrizeGroup(
    const GeometrizeImportData &data,
    const QString &groupName,
    const fls::Matrix3 &targetLocalToWorld,
    const QSizeF &targetLocalSize,
    bool includeBackground,
    QSet<QString> *outShapeIds = nullptr);

class GeometrizeImportDialog final : public QDialog {
public:
    struct Request {
        QString name;
        QString initialImagePath;
        QImage sourceImage;
        fls::Matrix3 targetLocalToWorld;
        QSizeF targetLocalSize;
        int sectionMaxShapes = 3000;
        int sectionUsedShapes = 0;
        bool hasSectionLimit = false;
        bool usingGuidePlacement = false;
    };

    explicit GeometrizeImportDialog(Request request, QWidget *parent = nullptr);
    ~GeometrizeImportDialog() override;

    GeometrizeImportData resultData() const { return resultData_; }
    QString resultName() const;
    bool includeBackground() const;
    bool usingGuidePlacement() const { return request_.usingGuidePlacement; }
    QSizeF targetLocalSize() const { return request_.targetLocalSize; }
    fls::Matrix3 targetLocalToWorld() const { return request_.targetLocalToWorld; }

protected:
    void closeEvent(QCloseEvent *event) override;
    void reject() override;

private:
    bool isBuiltInEngine() const;
    void updateEngineUi();
    void applyQualityPreset(int index);
    void browseExecutable();
    void browseImage();
    void loadExistingJson();
    void startGeneration();
    void startBuiltInGeneration();
    void startExternalGeneration();
    void stopGeneration();
    void shutdownWorkers();
    void handleProcessOutput();
    void handleProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void refreshLivePreview();
    void updateControlStates(bool running);
    void updateImageLabels();
    void updatePreviewPixmap(const QImage &image);
    void applyPreviewZoom(double newZoom);
    void resetPreviewView();
    void updateZoomReadout();
    void loadResultFromPath(const QString &jsonPath, bool acceptOnSuccess);
    QString findBestCheckpointJson() const;
    void savePreferences() const;

    Request request_;
    QImage sourceImage_;
    QImage latestPreviewImage_;
    QString sourceImagePath_;
    QString lastPreviewPath_;
    QString runOutputBase_;
    QString runPreviewPath_;
    QString runLogBuffer_;
    GeometrizeImportData resultData_;
    std::unique_ptr<QTemporaryDir> tempDir_;
    QProcess *process_ = nullptr;
    QTimer *previewTimer_ = nullptr;
    QThread *workerThread_ = nullptr;
    std::shared_ptr<std::atomic_bool> workerCancel_;
    bool builtInRunning_ = false;
    bool stoppingForKeep_ = false;
    bool closingDialog_ = false;
    int lastShapeCount_ = 0;
    int activeBudget_ = 0;

    QComboBox *engineCombo_ = nullptr;
    QComboBox *shapeSetCombo_ = nullptr;
    QComboBox *presetCombo_ = nullptr;
    QComboBox *detailFocusCombo_ = nullptr;
    QComboBox *edgeToleranceCombo_ = nullptr;
    QWidget *exeRow_ = nullptr;
    QLineEdit *exePathEdit_ = nullptr;
    QPushButton *exeBrowseButton_ = nullptr;
    QLineEdit *imagePathEdit_ = nullptr;
    QPushButton *imageBrowseButton_ = nullptr;
    QComboBox *backendCombo_ = nullptr;
    QComboBox *metricCombo_ = nullptr;
    QSpinBox *budgetSpin_ = nullptr;
    QSpinBox *maxResSpin_ = nullptr;
    QSpinBox *randomSamplesSpin_ = nullptr;
    QSpinBox *mutatedSamplesSpin_ = nullptr;
    QSpinBox *seedSpin_ = nullptr;
    QCheckBox *allowSkewCheck_ = nullptr;
    QCheckBox *protectAlphaCheck_ = nullptr;
    QCheckBox *multiPrimitiveCheck_ = nullptr;
    QCheckBox *forceOpaqueCheck_ = nullptr;
    QCheckBox *includeBackgroundCheck_ = nullptr;
    QLabel *shapeSetLabel_ = nullptr;
    QLabel *presetLabel_ = nullptr;
    QLabel *detailFocusLabel_ = nullptr;
    QLabel *edgeToleranceLabel_ = nullptr;
    QLabel *exeLabel_ = nullptr;
    QLabel *backendLabel_ = nullptr;
    QLabel *metricLabel_ = nullptr;
    QLabel *budgetInfoLabel_ = nullptr;
    std::shared_ptr<PreviewSyncState> previewSync_;
    ZoomablePreviewView *originalPreviewView_ = nullptr;
    ZoomablePreviewView *generatedPreviewView_ = nullptr;
    QLabel *zoomReadoutLabel_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QProgressBar *progressBar_ = nullptr;
    QPushButton *generateButton_ = nullptr;
    QPushButton *stopButton_ = nullptr;
    QPushButton *loadJsonButton_ = nullptr;
    QPushButton *insertButton_ = nullptr;
    QPushButton *cancelButton_ = nullptr;
};

} // namespace gui
