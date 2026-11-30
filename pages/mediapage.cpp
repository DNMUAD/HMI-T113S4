#include "mediapage.h"
#include "mediaservice.h"
#include "pagefactory.h"
#include "uimetrics.h"

#include <QComboBox>
#include <QDir>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QSlider>

MediaPage::MediaPage(QWidget *parent)
    : BasePage(tr("多媒体"), parent)
    , m_fileList(nullptr)
    , m_volume(nullptr)
    , m_state(nullptr)
{
}

void MediaPage::buildContent()
{
    // 硬约定：界面标注「软解」
    setHint(tr("软解：无硬解，仅 MP3 与 ≤720p H.264 可流畅播放，1080p 会卡。"
               " QVideoWidget 待 M4 接入（届时 .pro 追加 QT += multimediawidgets）。"));

    // 800x480 的可用高度只有约 218px（标题 30 + 提示 48 + 状态 24 + 日志 80 + 边距）。
    // 这一页控件多，必须横向合并：视频区 70 + 文件行 42 + 音量行 30 + 按钮行 42
    // = 196，加上 3 道 6px 间距正好放得下一屏，不出现"按钮被切一半"。
    QFrame *video = new QFrame(this);
    video->setObjectName(QStringLiteral("videoPlaceholder"));
    video->setFixedHeight(70);
    video->setFrameShape(QFrame::Box);
    QLabel *ph = new QLabel(tr("视频输出区（M4 接 QVideoWidget）"), video);
    ph->setObjectName(QStringLiteral("videoPlaceholderText"));   // 颜色单独给，QSS 不继承到子控件
    ph->setAlignment(Qt::AlignCenter);
    QGridLayout *phLayout = new QGridLayout(video);
    phLayout->setContentsMargins(0, 0, 0, 0);
    phLayout->addWidget(ph, 0, 0, Qt::AlignCenter);
    addWidget(video);

    // 文件下拉 + 播放按钮同一行：播放是这一页的主操作，
    // 紧挨着选中的文件放，比塞进下面按钮行里更容易点到。
    QWidget *fileRow = new QWidget(this);
    QHBoxLayout *fileRowLayout = new QHBoxLayout(fileRow);
    fileRowLayout->setContentsMargins(0, 0, 0, 0);
    fileRowLayout->setSpacing(UiMetrics::PageSpacing);

    m_fileList = new QComboBox(fileRow);
    fileRowLayout->addWidget(m_fileList, 1);
    reloadMediaList();

    CardButton *play = newButton(tr("播放"), [this]() {
        MediaService::instance()->open(m_fileList->currentData().toString());
    }, QString(), true);
    play->setMaximumWidth(140);
    fileRowLayout->addWidget(play);
    addWidget(fileRow);

    // 音量条 + 播放状态同一行：两者都是"当前状态"类信息，各占一行会把按钮顶出可视区。
    QWidget *volumeRow = new QWidget(this);
    QHBoxLayout *volumeRowLayout = new QHBoxLayout(volumeRow);
    volumeRowLayout->setContentsMargins(0, 0, 0, 0);
    volumeRowLayout->setSpacing(UiMetrics::PageSpacing);

    QLabel *volumeCaption = new QLabel(tr("音量"), volumeRow);
    volumeCaption->setObjectName(QStringLiteral("keyCaption"));
    volumeRowLayout->addWidget(volumeCaption);

    m_volume = new QSlider(Qt::Horizontal, volumeRow);
    m_volume->setRange(0, 100);
    m_volume->setValue(70);
    connect(m_volume, &QSlider::valueChanged, this, [](int v) {
        MediaService::instance()->setVolume(v);
    });
    volumeRowLayout->addWidget(m_volume, 1);

    m_state = new QLabel(tr("就绪"), volumeRow);
    m_state->setObjectName(QStringLiteral("mediaState"));
    m_state->setMinimumWidth(150);
    m_state->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    volumeRowLayout->addWidget(m_state);
    addWidget(volumeRow);

    // 三个次要操作并排一行（单行按钮 42px），不再用两行网格：
    // 两行网格要 114px，放进来必然触发滚动。
    QWidget *buttonRow = new QWidget(this);
    QHBoxLayout *buttonRowLayout = new QHBoxLayout(buttonRow);
    buttonRowLayout->setContentsMargins(0, 0, 0, 0);
    buttonRowLayout->setSpacing(UiMetrics::PageSpacing);
    buttonRowLayout->addWidget(newButton(tr("暂停"), []() {
        MediaService::instance()->pause();
    }, QString()), 1);
    buttonRowLayout->addWidget(newButton(tr("停止"), []() {
        MediaService::instance()->stop();
    }, QString()), 1);
    buttonRowLayout->addWidget(newButton(tr("刷新列表"), [this]() {
        reloadMediaList();
    }, QString()), 1);
    addWidget(buttonRow);

    connect(MediaService::instance(), &MediaService::stateChanged, this,
            [this](const QString &state, const QString &detail) {
        m_state->setText(detail.isEmpty() ? state : state + QStringLiteral(" · ") + detail);
    });
}

void MediaPage::reloadMediaList()
{
    m_fileList->clear();
    const QStringList filters = QStringList() << QStringLiteral("*.mp3") << QStringLiteral("*.mp4")
                                              << QStringLiteral("*.wav") << QStringLiteral("*.avi");
    for (const QString &root : MediaService::mediaRoots()) {
        QDir dir(root);
        if (!dir.exists())
            continue;
        const QFileInfoList files = dir.entryInfoList(filters, QDir::Files, QDir::Name);
        for (const QFileInfo &fi : files)
            m_fileList->addItem(fi.fileName(), fi.absoluteFilePath());
    }
    if (m_fileList->count() == 0)
        m_fileList->addItem(tr("（未找到媒体文件）"), QString());
}

HMI_REGISTER_PAGE("media", 30, QT_TR_NOOP("多媒体"), MediaPage)
