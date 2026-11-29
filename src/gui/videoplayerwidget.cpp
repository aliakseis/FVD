#include "videoplayerwidget.h"

#include <QDesktopServices>
#include <QMessageBox>
#include <QPointer>
#include <QResizeEvent>
#include <QMenu>
#include <QApplication>
#include <QClipboard>
#include <QFileInfo>
#include <QDialog>
#include <QListWidget>
#include <QDialogButtonBox>
#include <QVBoxLayout>
#include <QPushButton>

#include "descriptionpanel.h"
#include "downloadentity.h"
#include "global_functions.h"
#include "mainwindow.h"
#include "player/ffmpegdecoder.h"
#include "playerheader.h"
#include "spinner.h"
#include "videocontrol.h"
#include "videoprogressbar.h"
#include "videowidget.h"
#include "customdockwidget.h"
#include "utilities/filesystem_utils.h"

VideoPlayerWidget* VideoPlayerWidgetInstance()
{
    if (auto mainWindow = MainWindow::Instance())
    {
        return mainWindow->getPlayer();
    }
    return nullptr;
}

bool fileIsInUse(VideoPlayerWidget* videoPlayer, DownloadEntity* entity)
{
    if (nullptr == videoPlayer->currentDownload() || nullptr == entity)
    {
        return false;
    }
    if (videoPlayer->currentDownload() == entity)
    {
        return true;
    }

    return QFileInfo(videoPlayer->currentFilename()) == QFileInfo(entity->filename());
}

enum
{
    PROGRESSBAR_VISIBLE_HEIGHT = 5
};

VideoPlayerWidget::VideoPlayerWidget(QWidget* parent)
    : QFrame(parent),
      m_descriptionPanel(nullptr),
      m_controls(nullptr),
      m_progressBar(nullptr),
      m_currentDownload(nullptr),
      m_spinner(nullptr),
      m_videoWidget(new VideoWidget(this))
{
    setContextMenuPolicy(Qt::CustomContextMenu);

    qRegisterMetaType<QPointer<DownloadEntity> >("QPointer<DownloadEntity>");
    VERIFY(connect(this, SIGNAL(playDownloadEntityAsynchronously(const QPointer<DownloadEntity>&)),
                   SLOT(onPlayDownloadEntityAsynchronously(const QPointer<DownloadEntity>&)), Qt::QueuedConnection));
    connect(this, &QWidget::customContextMenuRequested, this, &VideoPlayerWidget::onCustomContextMenuRequested);
    VERIFY(connect(getDecoder(), SIGNAL(fileReleased(bool)), SLOT(updateViewOnVideoStop(bool))));
    VERIFY(connect(getDecoder(), SIGNAL(playingFinished()), SLOT(onPlayingFinished())));
    VERIFY(connect(getDecoder(), SIGNAL(fileProbablyNotFull()), SLOT(disableSeeking())));
    VERIFY(connect(getDecoder(), SIGNAL(downloadPendingStarted()), SLOT(showSpinner())));
    VERIFY(connect(getDecoder(), SIGNAL(downloadPendingFinished()), SLOT(hideSpinner())));

    connect(getDecoder(), &FFmpegDecoder::fileLoaded, this, &VideoPlayerWidget::onFileLoaded);

    getDecoder()->setDownloadBufferingAwait(1);

    setDisplay(m_videoWidget);
    m_spinner = new Spinner(m_videoWidget);
    m_spinner->hide();
    m_spinner->setObjectName("bufferingSpinner");
    m_videoWidget->installEventFilter(this);
}

void VideoPlayerWidget::setVideoFilename(const QString& fileName) { m_currentFile = fileName; }

VideoDisplay* VideoPlayerWidget::getCurrentDisplay() { return VideoPlayer::getCurrentDisplay(); }

void VideoPlayerWidget::processPreviewEntity()
{
    qDebug() << "--- VideoPlayerWidget::processPreviewEntity ---";
    Q_ASSERT(m_progressBar != nullptr);
    setState(PendingHeader);
    m_progressBar->seekingEnable(true);

    switch (m_currentDownload->state())
    {
    case kQueued:
        VERIFY(connect(m_currentDownload, SIGNAL(fileCreated(QString)), SLOT(setVideoFilename(QString))));
        VERIFY(connect(m_currentDownload, SIGNAL(progressChanged(qint64, qint64)),
                       SLOT(downloadingToPreview(qint64, qint64))));
        VERIFY(connect(m_currentDownload, SIGNAL(progressChanged(qint64, qint64)), getDecoder(),
                       SLOT(limitPlayback(qint64, qint64))));
        VERIFY(connect(m_currentDownload, SIGNAL(finished()), getDecoder(), SLOT(resetLimitPlayback())));
        VERIFY(connect(m_currentDownload, SIGNAL(stateChanged(DownloadState, DownloadState)),
                       SLOT(onDownloadStateChanged(DownloadState, DownloadState))));
        break;
    case kFinished:
        m_progressBar->displayDownloadProgress(m_currentDownload->totalFileSize(), m_currentDownload->totalFileSize());
        playFile(m_currentDownload->filename());
        break;
    case kDownloading:
    case kPaused:
        VERIFY(connect(m_currentDownload, SIGNAL(progressChanged(qint64, qint64)),
                       SLOT(downloadingToPreview(qint64, qint64))));
        VERIFY(connect(m_currentDownload, SIGNAL(progressChanged(qint64, qint64)), getDecoder(),
                       SLOT(limitPlayback(qint64, qint64))));
        VERIFY(connect(m_currentDownload, SIGNAL(finished()), getDecoder(), SLOT(resetLimitPlayback())));
        break;
    case kFailed:
        setState(InitialState);
        hideSpinner();
        emit showPlaybutton(true);
        break;
    }
}

void VideoPlayerWidget::downloadingToPreview(qint64 bytesReceived, qint64 bytesTotal)
{
    double factor = 0.02;  // 2%
    if (bytesTotal < 1024 * 1024 / 2)
    {
        factor = 0.5;
    }
    else if (bytesTotal < 1 * 1024 * 1024)
    {
        factor = 0.2;
    }
    else if (bytesTotal < 5 * 1024 * 1024)
    {
        factor = 0.1;
    }
    else if (bytesTotal < 10 * 1024 * 1024)
    {
        factor = 0.05;
    }
    else if (bytesTotal < 50 * 1024 * 1024)
    {
        factor = 0.04;
    }
    else if (bytesTotal < 100 * 1024 * 1024)
    {
        factor = 0.03;
    }

    if (bytesReceived > bytesTotal * factor)  // 1% startup
    {
        qDebug() << "Opening file: " << m_currentFile << " at " << bytesReceived << " byte of " << bytesTotal
                 << " bytes";
        VERIFY(disconnect((QObject*)sender(), SIGNAL(progressChanged(qint64, qint64)), this,
                          SLOT(downloadingToPreview(qint64, qint64))));
        qDebug() << "File open with ffmpeg decoder...";
        playFile(m_currentFile);
    }
    else
    {
        if (!m_spinner->isVisible() && state() == PendingHeader)
        {
            showSpinner();
            m_videoWidget->hidePlayButton();
        }
    }
}

void VideoPlayerWidget::setEntity(RemoteVideoEntity* entity, DownloadEntity* downloadEntity, int rowNumber)
{
    if (m_currentEntity == entity && downloadEntity == nullptr)
        return;

    m_currentEntity = entity;
    m_selectedDownload = downloadEntity;
    m_selectedRowNumber = rowNumber;
    if (state() == InitialState)
    {
        if ((m_currentDownload != nullptr) && m_currentDownload->visibilityState() == visTemp)
        {
            m_currentDownload->getParent()->deleteTempDE(m_currentDownload);  // delete m_currentDownload;
            hideSpinner();
            emit showPlaybutton(true);
        }
        if (entity != nullptr)
        {
            m_videoWidget->setPreviewPicture(entity);
            m_playerHeader->setVideoTitle(entity->m_videoInfo.videoTitle);
            m_descriptionPanel->setDescription(entity->m_videoInfo.strategyName, 
                entity->m_videoInfo.description,
                downloadEntity? downloadEntity->currentResolution() : entity->prefResolution(),
                rowNumber);
        }
        else
        {
            m_playerHeader->setVideoTitle({});
            m_descriptionPanel->resetDescription();
        }

        m_currentDownload = nullptr;
    }
}

void VideoPlayerWidget::openVideoInBrowser(bool alt)
{
    if (alt)
    {
        if (DownloadEntity* download = m_currentDownload ? m_currentDownload : m_selectedDownload)
        {
            utilities::SelectFile(download->filename(), global_functions::GetVideoFolder());
        }
    }
    else if (m_currentEntity != nullptr)
    {
        QDesktopServices::openUrl(m_currentEntity->m_videoInfo.originalUrl);
    }
}

void VideoPlayerWidget::enqueueDownloadEntity(DownloadEntity* entity)
{
    if (!entity) return;
    m_playbackQueue.push_back(QPointer<DownloadEntity>(entity));
    // In repeat-queue mode, new items are appended to the repeating cycle.

    if (!getDecoder()->isFileLoaded())
        playNextQueued();
}

void VideoPlayerWidget::enqueueDownloadEntities(const QList<DownloadEntity*>& entities)
{
    for (DownloadEntity* entity : entities)
        if (entity)
            m_playbackQueue.push_back(QPointer<DownloadEntity>(entity));

    if (!getDecoder()->isFileLoaded())
        playNextQueued();
}

int VideoPlayerWidget::queuedCount() const
{
    int count = 0;
    for (const auto& item : m_playbackQueue)
        if (!item.isNull()) ++count;
    return count;
}

void VideoPlayerWidget::playNextQueued()
{
    //if (m_repeatQueue)
    //{
        // Keep queue entries intact and cycle through the list. Start at the
        // first item when playback entered the queue from outside it.
        if (m_playbackQueue.isEmpty())
        {
            m_repeatQueueIndex = -1;
            return;
        }
        const int count = m_playbackQueue.size();
        const bool fromBeginning = m_repeatQueueIndex == -1;
        for (int attempts = 0; attempts < count; ++attempts)
        {
            m_repeatQueueIndex = (m_repeatQueueIndex + 1 + count) % count;
            if (!m_repeatQueue && !fromBeginning && m_repeatQueueIndex == 0)
            {
                m_repeatQueueIndex = -1;
                return;
            }
            QPointer<DownloadEntity> next = m_playbackQueue.at(m_repeatQueueIndex);
            if (!next.isNull())
            {
                playDownloadEntity(next.data());
                return;
            }
        }
        //return;
    //}

    //while (!m_playbackQueue.isEmpty())
    //{
    //    QPointer<DownloadEntity> next = m_playbackQueue.front();
    //    m_playbackQueue.remove(0);
    //    if (!next.isNull())
    //    {
    //        playDownloadEntity(next.data());
    //        return;
    //    }
    //}
}

void VideoPlayerWidget::showPlaybackQueue()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Playback queue"));
    dialog.resize(380, 420);
    auto* layout = new QVBoxLayout(&dialog);
    auto* list = new QListWidget(&dialog);
    layout->addWidget(list);
    auto refresh = [this, list]() {
        list->clear();
        for (const auto& item : m_playbackQueue)
            if (!item.isNull()) list->addItem(item->videoTitle());
    };
    refresh();
    auto* buttons = new QDialogButtonBox(&dialog);
    auto* remove = buttons->addButton(tr("Remove"), QDialogButtonBox::ActionRole);
    auto* clear = buttons->addButton(tr("Clear"), QDialogButtonBox::ActionRole);
    auto* playNext = buttons->addButton(tr("Play next"), QDialogButtonBox::ActionRole);
    buttons->addButton(QDialogButtonBox::Close);
    layout->addWidget(buttons);
    connect(remove, &QPushButton::clicked, &dialog, [this, list, refresh]() {
        int row = list->currentRow();
        if (row >= 0 && row < m_playbackQueue.size())
        {
            m_playbackQueue.remove(row);
            if (m_repeatQueueIndex >= row) --m_repeatQueueIndex;
            if (m_repeatQueueIndex >= m_playbackQueue.size()) m_repeatQueueIndex = -1;
        }
        refresh();
    });
    connect(clear, &QPushButton::clicked, &dialog, [this, refresh]() {
        m_playbackQueue.clear();
        m_repeatQueueIndex = -1;
        refresh();
    });
    connect(playNext, &QPushButton::clicked, &dialog, [this, list, refresh]() {
        int row = list->currentRow();
        //if (row > 0 && row < m_playbackQueue.size())
        //{
        //    auto item = m_playbackQueue.takeAt(row);
        //    m_playbackQueue.prepend(item);
        //    if (m_repeatQueueIndex >= 0)
        //        m_repeatQueueIndex = (m_repeatQueueIndex + 1) % m_playbackQueue.size();
        //}
        if (row >= 0 && row < m_playbackQueue.size())
            m_repeatQueueIndex = row - 1;
        refresh();
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.exec();
}

void VideoPlayerWidget::playDownloadEntity(DownloadEntity* entity, int rowNumber)
{
    Q_ASSERT(entity);
    m_selectedRowNumber = rowNumber;
    m_currentEntity = entity->getParent();
    emit playDownloadEntityAsynchronously(entity);
}

void VideoPlayerWidget::onPlayDownloadEntityAsynchronously(const QPointer<DownloadEntity>& e)
{
    if (e.isNull())
    {
        return;
    }

    DownloadEntity* entity = e.data();

    if (//m_currentDownload != nullptr && 
        entity != m_currentDownload)
    {
        stopVideo(false);
    }

    m_currentDownload = entity;
    m_currentFile = m_currentDownload->filename();
    if (entity->state() == kPaused && entity->visibilityState() == visTemp)
    {
        RemoteVideoEntity::startTempDownloading(entity);
    }

    // make sure we don't connect to the progress bar
    disconnect(m_currentDownload, nullptr, m_progressBar, nullptr);

    // Change download position
    VERIFY(connect(m_currentDownload, SIGNAL(progressChanged(qint64, qint64)), m_progressBar,
                   SLOT(displayDownloadProgress(qint64, qint64)), Qt::UniqueConnection));

    // Process file opening
    processPreviewEntity();

    emit playingDownloadEntity(m_currentDownload);
}

void VideoPlayerWidget::startPreviewDownload()
{
    if (m_currentEntity != nullptr)
    {
        // Stop playing if we already have started player
        if (m_currentDownload != nullptr)
        {
            getDecoder()->close(true);
        }

        DownloadEntity* current = (m_selectedDownload != nullptr)
            ? m_selectedDownload.data() : m_currentEntity->actualDownload();

        if (current == nullptr)
        {
            current = m_currentEntity->requestStartDownload(visTemp);
            if (current->state() != kFailed)  // We don't resurrect preview downloads
            {
                m_videoWidget->hidePlayButton();
                showSpinner();
            }
            else
            {
                current->getParent()->deleteTempDE(current);  // delete m_currentDownload;
                return;
            }
        }
        else if (current->state() == kQueued)
        {
            current->startDownloadWithHighestPriority();
            m_videoWidget->hidePlayButton();
            showSpinner();
        }

        playDownloadEntity(current, m_selectedRowNumber);
    }
}

void VideoPlayerWidget::setDefaultPreviewPicture() { m_videoWidget->setDefaultPreviewPicture(); }

QString VideoPlayerWidget::currentFilename() const { return m_currentFile; }

void VideoPlayerWidget::setProgressbar(VideoProgressBar* progressbar)
{
    Q_ASSERT(progressbar);
    m_progressBar = progressbar;
    VERIFY(connect(getDecoder(), SIGNAL(changedFramePosition(qint64, qint64)), m_progressBar,
                   SLOT(displayPlayedProgress(qint64, qint64))));
    progressbar->installEventFilter(this);
}

void VideoPlayerWidget::setVideoHeader(PlayerHeader* videoHeader)
{
    Q_ASSERT(videoHeader);
    m_playerHeader = videoHeader;
    videoHeader->installEventFilter(this);
}

void VideoPlayerWidget::setControl(VideoControl* controlWidget)
{
    Q_ASSERT(controlWidget);
    m_controls = controlWidget;
    controlWidget->installEventFilter(this);
}

void VideoPlayerWidget::stopVideo(bool showDefaultImage)
{
    m_repeatedPlaying = false;
    hideSpinner();
    if (!getDecoder()->isFileLoaded())
    {
        updateViewOnVideoStop(showDefaultImage);
    }
    else
    {
        Q_ASSERT(m_currentDownload);
        getDecoder()->setDefaultImageOnClose(showDefaultImage);
        getDecoder()->close(true);
        RemoteVideoEntity::pauseTempDE(m_currentDownload);
        // signal will call stopVideoProcess()
    }
}

void VideoPlayerWidget::playFile(QString fileName)
{
    hideSpinner();
    if (QFile::exists(fileName))
    {
        Q_ASSERT(!fileName.isEmpty());
        m_currentFile.clear();
        FFmpegDecoder* decoder = getDecoder();
        m_openingFile = true;
        decoder->openFile(fileName);
        m_openingFile = false;
        m_currentFile = std::move(fileName);
        const bool fromPendingHeaderPaused = state() == PendingHeaderPaused;
        if (fromPendingHeaderPaused)
        {
            decoder->play(true);
            setState(Paused);
        }
        else
        {
            decoder->play();
            setState(Playing);
            emit showPlaybutton(false);
        }

        if (!m_videoWidget->isFullScreen())
        {
            updateLayout(fromPendingHeaderPaused);
        }
    }
    else
    {
        m_progressBar->setDownloadedCounter(0);
        setState(InitialState);
        emit showPlaybutton(true);
        QMessageBox::information(this, tr(PROJECT_NAME),
                                 tr("File %1 cannot be played as it doesn't exist.").arg(fileName));
    }
}

QObjectList VideoPlayerWidget::MRU() const
{
    QObjectList result;
    for (const auto& o : qAsConst(m_mruList))
    {
        if (o)
            result.push_back(o);
    }
    return result;
}

void VideoPlayerWidget::setMRU(const QObjectList& ents)
{
    QList<DownloadEntity*> deList;
    std::transform(ents.begin(), ents.end(), std::back_inserter(deList),
        [](QObject* const o) { return qobject_cast<DownloadEntity*>(o); });
    deList.removeAll(nullptr);

    m_mruList = { deList.begin(), deList.end() };
}

void VideoPlayerWidget::pauseVideo()
{
    if (state() == Playing && getDecoder()->pauseResume())
    {
        setState(Paused);
    }
}

QObjectList VideoPlayerWidget::playbackQueue() const
{
    QObjectList result;
    for (const auto& o : qAsConst(m_playbackQueue))
    {
        if (o)
            result.push_back(o);
    }
    return result;
}

void VideoPlayerWidget::setPlaybackQueue(const QObjectList& ents)
{
    QList<DownloadEntity*> deList;
    std::transform(ents.begin(), ents.end(), std::back_inserter(deList),
        [](QObject* const o) { return qobject_cast<DownloadEntity*>(o); });
    deList.removeAll(nullptr);

    m_playbackQueue = { deList.begin(), deList.end() };
}

bool VideoPlayerWidget::isPaused() { return (state() == Paused); }

void VideoPlayerWidget::seekByPercent(float percent, int64_t totalDuration)
{
    getDecoder()->seekByPercent(percent, totalDuration);
}

void VideoPlayerWidget::playPauseButtonAction()
{
    switch (state())
    {
    case InitialState:
        if (m_currentEntity == nullptr)
            return;
    case Paused:  // fall through
        emit showPlaybutton(false);
        if (isPaused())
        {
            resumeVideo();
        }
        else
        {
            startPreviewDownload();
        }
        break;
    case PendingHeaderPaused:
        emit showPlaybutton(false);
        setState(PendingHeader);
        break;
    case Playing:
        emit showPlaybutton(true);
        pauseVideo();
        break;
    case PendingHeader:
        emit showPlaybutton(true);
        setState(PendingHeaderPaused);
        break;
    }
}

void VideoPlayerWidget::resumeVideo()
{
    if (state() == Paused && getDecoder()->pauseResume())  // It actually resumes
    {
        setState(Playing);
    }
}

void VideoPlayerWidget::updateViewOnVideoStop(bool showDefaultImage /* = false*/)
{
    if (!m_repeatedPlaying || m_currentFile.isEmpty())
    {
        if (m_videoWidget->isFullScreen())
        {
            m_videoWidget->fullScreen(false);
        }

        emit showPlaybutton(true);

        if (m_currentDownload != nullptr)
        {
            disconnect(m_currentDownload, nullptr, m_progressBar, nullptr);
            disconnect(m_currentDownload, nullptr, getDecoder(), nullptr);
        }

        if (m_currentEntity != nullptr)
        {
            m_descriptionPanel->setDescription(m_currentEntity->m_videoInfo.strategyName,
                m_currentEntity->m_videoInfo.description,
                m_currentDownload? m_currentDownload->currentResolution() : m_currentEntity->prefResolution(),
                m_selectedRowNumber);
            m_progressBar->resetProgress();
            m_playerHeader->setVideoTitle(m_currentEntity->m_videoInfo.videoTitle);
        }
        else
        {
            m_currentFile = QString();
            m_progressBar->resetProgress();
            m_playerHeader->setVideoTitle({});
            m_descriptionPanel->resetDescription();
        }
        setState(InitialState);

        if (showDefaultImage)
        {
            m_videoWidget->setPreviewPicture(m_currentEntity);
        }
    }

    emit fileReleased();
}

VideoPlayerWidget::~VideoPlayerWidget() 
{
    m_repeatedPlaying = false;
    stopVideo();
}

void VideoPlayerWidget::resizeEvent(QResizeEvent* event)
{
    Q_UNUSED(event);
    updateLayout();
}

bool VideoPlayerWidget::eventFilter(QObject* object, QEvent* event)
{
    if (event->type() == QEvent::KeyRelease)
    {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Space)
        {
            playPauseButtonAction();
        }
    }
    return QFrame::eventFilter(object, event);
}

void VideoPlayerWidget::setDefaultDisplay() { setDisplay(new VideoWidget()); }

void VideoPlayerWidget::updateLayout(bool fromPendingHeaderPaused /* = false*/)
{
    int currWidth = width();
    int currHeight = height();

    const int controlsHeight = m_controls->getHeight();
    const int minDescHeight = m_descriptionPanel->minimumHeight();

    const int minPlayerHeight = currHeight - controlsHeight - minDescHeight;
    int playerWidth = currWidth;
    int playerHeight = 0;
    int yPos = 1;
    FFmpegDecoder* dec = getDecoder();
    Q_ASSERT(dec != nullptr);
    if (state() == InitialState || state() == PendingHeader || state() == PendingHeaderPaused)
    {
        double aspectRatio = (double)m_videoWidget->getPictureSize().height() / m_videoWidget->getPictureSize().width();
        playerHeight = aspectRatio * playerWidth;
        // Display too big: do recalculation
        if (playerHeight > minPlayerHeight)  // TODO: code refactoring
        {
            playerHeight = minPlayerHeight;
            playerWidth = (int)(minPlayerHeight / aspectRatio);
        }

        m_videoWidget->setGeometry(0, yPos, playerWidth, playerHeight);

        QImage previewPic = m_videoWidget->startImageButton().scaled(playerWidth, playerHeight,
                                                                     Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (m_videoWidget->startImageButton() == m_videoWidget->noPreviewImage())
        {
            m_videoWidget->showPicture(previewPic);
        }
        else
        {
            m_videoWidget->updatePlayButton();
            m_videoWidget->showPicture(m_videoWidget->drawPreview(previewPic));
        }
    }
    else if (dec->isPlaying())
    {
        double aspectRatio = 1. / dec->aspectRatio();
        playerHeight = playerWidth * aspectRatio;
        // Display too big: do recalculation
        if (playerHeight > minPlayerHeight)
        {
            playerHeight = minPlayerHeight;
            playerWidth = (int)(minPlayerHeight / aspectRatio);
        }

        if (m_videoWidget->isFullScreen())
        {
            m_videoWidget->setGeometry(0, 0, currWidth, currHeight);
        }
        else
        {
            m_videoWidget->setGeometry(0, yPos, playerWidth, playerHeight);
        }
    }

    yPos += playerHeight;

    m_spinner->move(0, 0);
    m_spinner->resize(playerWidth, yPos);

    if (m_progressBar != nullptr)
    {
        yPos += PROGRESSBAR_VISIBLE_HEIGHT;
        int progressHeight = m_progressBar->height();
        m_progressBar->move(0, yPos - (progressHeight + PROGRESSBAR_VISIBLE_HEIGHT) / 2);
        m_progressBar->resize(playerWidth, progressHeight);
    }

    int controlsPos = (playerWidth - m_controls->getWidth()) / 2;
    if (controlsPos < 0)
    {
        controlsPos = 0;
    }
    m_controls->move(controlsPos, yPos);
    m_controls->resize(m_controls->getWidth(), controlsHeight);
    yPos += controlsHeight;

    m_descriptionPanel->move(0, yPos);
    m_descriptionPanel->resize(playerWidth, currHeight - yPos);
}

void VideoPlayerWidget::prepareToExit() 
{
    m_repeatedPlaying = false;
    VERIFY(disconnect(getDecoder(), SIGNAL(playingFinished()), this, SLOT(onPlayingFinished())));
    //onPlayingFinished(); 
}

void VideoPlayerWidget::onPlayingFinished()
{
    if (!m_openingFile)
    {
        // A repeating queue takes precedence over repeating the current video.
        if (m_repeatQueue && queuedCount() > 0)
        {
            playNextQueued();
            return;
        }

        // In ordinary queue mode, queued items take precedence over Repeat playing.
        if (queuedCount() > 0)
        {
            playNextQueued();
            return;
        }

        if (m_repeatedPlaying && !m_currentFile.isEmpty())
        {
            playFile(m_currentFile);
            return;
        }
    }

    if ((m_videoWidget != nullptr) && m_videoWidget->isFullScreen())
        m_videoWidget->fullScreen(false);
}

// TODO: not needed more, now seeking is using dynamic update
void VideoPlayerWidget::disableSeeking() { Q_ASSERT(m_progressBar != nullptr); }

void VideoPlayerWidget::onDownloadStateChanged(DownloadState newState, DownloadState prevState)
{
    Q_UNUSED(prevState)
    if (newState == kFailed && state() == PendingHeader)
    {
        disconnect(m_currentDownload, nullptr, m_progressBar, nullptr);
        disconnect(m_currentDownload, nullptr, getDecoder(), nullptr);
        setState(InitialState);
    }
}

void VideoPlayerWidget::onCustomContextMenuRequested(const QPoint& pos)
{
    QMenu menu(this);

    // 1) "Repeat playing" action (checkable)
    QAction* repeatAction = menu.addAction(tr("Repeat playing"));
    repeatAction->setCheckable(true);
    repeatAction->setChecked(m_repeatedPlaying);

    QAction* repeatQueueAction = menu.addAction(tr("Repeat queue"));
    repeatQueueAction->setCheckable(true);
    repeatQueueAction->setChecked(m_repeatQueue);
    repeatQueueAction->setEnabled(queuedCount() > 0 || m_repeatQueue);

    const bool isFullScreen = m_videoWidget && m_videoWidget->isFullScreen();

    QAction* queueAction = menu.addAction(tr("Playback queue (%1)").arg(queuedCount()));
    menu.addSeparator();

    // 2) "Full screen" / "Exit full screen" action
    QAction* fullScreenAction = menu.addAction(
        isFullScreen ? tr("Exit Full Screen") : tr("Full Screen"));

    QAction* showInFolderAction = nullptr;
    QAction* showInLibraryAction = nullptr;
    if (DownloadEntity* download = m_currentDownload ? m_currentDownload : m_selectedDownload)
    {
        showInFolderAction = menu.addAction(tr("Show in folder"));
        showInLibraryAction = menu.addAction(tr("Show in Library"));
    }
    QAction* copyImageToClipboardAction = nullptr;
    if (m_videoWidget != nullptr)
    {
        copyImageToClipboardAction = menu.addAction(tr("Copy image to Clipboard"));
    }
    QAction* copyUrlToClipboardAction = nullptr;
    if (m_currentEntity != nullptr)
    {
        copyUrlToClipboardAction = menu.addAction(tr("Copy URL to Clipboard"));
    }

    std::map<QAction*, DownloadEntity*> recentEntities;
    bool mruAdded = false;
    for (const auto& o : qAsConst(m_mruList))
    {
        if (o && o != m_currentDownload)
        {
            if (auto currentEntity = o->getParent())
            {
                if (!mruAdded)
                {
                    menu.addSeparator();
                    mruAdded = true;
                }
                QAction* action = menu.addAction(currentEntity->m_videoInfo.videoTitle);
                recentEntities[action] = o;
            }
        }
    }

    // Show the menu at the cursor position
    QAction* chosen = menu.exec(QCursor::pos());
    if (!chosen)
        return;

    // Handle the user's choice
    if (chosen == repeatAction) {
        m_repeatedPlaying = repeatAction->isChecked();
        if (m_repeatedPlaying)
            m_repeatQueue = false;
    }
    else if (chosen == repeatQueueAction) {
        m_repeatQueue = repeatQueueAction->isChecked();
        if (m_repeatQueue)
        {
            m_repeatedPlaying = false;
            //m_repeatQueueIndex = -1;
            if (!getDecoder()->isFileLoaded())
                playNextQueued();
        }
        else
        {
            //m_repeatQueueIndex = -1;
        }
    }
    else if (chosen == queueAction) {
        showPlaybackQueue();
    }
    else if (chosen == fullScreenAction) {
        if (isFullScreen)
            m_videoWidget->fullScreen(false);
        else
            MainWindow::Instance()->dockWidget()->setVisibilityState(CustomDockWidget::FullScreen);
    }
    else if (chosen == showInFolderAction)
    {
        if (DownloadEntity* download = m_currentDownload ? m_currentDownload : m_selectedDownload)
        {
            utilities::SelectFile(download->filename(), global_functions::GetVideoFolder());
        }
    }
    else if (chosen == showInLibraryAction)
    {
        if (DownloadEntity* download = m_currentDownload ? m_currentDownload : m_selectedDownload)
        {
            MainWindow::Instance()->openLibraryTab(download);
        }
    }
    else if (chosen == copyImageToClipboardAction)
    {
        if (m_videoWidget != nullptr)
        {
            QPixmap pixmap = m_videoWidget->toQPixmap();
            QApplication::clipboard()->setPixmap(pixmap, QClipboard::Clipboard);
        }
    }
    else if (chosen == copyUrlToClipboardAction)
    {
        if (m_currentEntity != nullptr)
        {
            QApplication::clipboard()->setText(m_currentEntity->m_videoInfo.originalUrl, QClipboard::Clipboard);
        }
    }
    else
    {
        auto it = recentEntities.find(chosen);
        if (it != recentEntities.end())
        {
            m_mruList.removeAll(it->second);
            playDownloadEntity(it->second);
        }
    }
}

void VideoPlayerWidget::showSpinner() { m_spinner->show(); }

void VideoPlayerWidget::hideSpinner() { m_spinner->hide(); }

enum { MAX_MRU_SIZE = 25 };

void VideoPlayerWidget::onFileLoaded()
{
    if (m_currentDownload != nullptr)
    {
        m_mruList.removeAll(m_currentDownload);
        m_mruList.removeAll(nullptr);
        m_mruList.push_front(m_currentDownload);
        if (m_mruList.size() > MAX_MRU_SIZE)
            m_mruList.resize(MAX_MRU_SIZE);
        MainWindow::Instance()->askForSavingModel();

        if (m_currentEntity != nullptr)
        {
            QString resolution = m_currentDownload->currentResolution();
            if (resolution.isEmpty())
                resolution = getDecoder()->getResolution();
            m_descriptionPanel->setDescription(m_currentEntity->m_videoInfo.strategyName,
                m_currentEntity->m_videoInfo.description,
                resolution,
                m_selectedRowNumber);
        }
    }
}
