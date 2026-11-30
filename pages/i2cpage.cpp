#include "i2cpage.h"
#include "i2cservice.h"
#include "pagefactory.h"
#include "uimetrics.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QSpinBox>
#include <QWidget>

I2cPage::I2cPage(QWidget *parent)
    : BasePage(tr("I2C 总线"), parent)
    , m_address(nullptr)
    , m_register(nullptr)
{
}

void I2cPage::buildContent()
{
    setHint(tr("/dev/i2c-2 · 只读扫描 0x03–0x77（I2C_RDWR + I2C_M_RD），默认不写寄存器，避免打扰触摸 0x5d。"));

    // 地址 + 寄存器同一行：两者成对使用，并排省下一行高度。
    // 每行左侧加一句短标签——两个 0x 前缀的数字框并排时，
    // 光看数值分不清哪个是器件地址、哪个是寄存器。
    QWidget *paramRow = new QWidget(this);
    QHBoxLayout *paramRowLayout = new QHBoxLayout(paramRow);
    paramRowLayout->setContentsMargins(0, 0, 0, 0);
    paramRowLayout->setSpacing(UiMetrics::PageSpacing);

    QLabel *addrCaption = new QLabel(tr("地址"), paramRow);
    addrCaption->setObjectName(QStringLiteral("keyCaption"));
    paramRowLayout->addWidget(addrCaption);

    m_address = new QSpinBox(paramRow);
    m_address->setRange(0x03, 0x77);
    m_address->setDisplayIntegerBase(16);
    m_address->setPrefix(QStringLiteral("0x"));
    m_address->setValue(0x5d);
    paramRowLayout->addWidget(m_address, 1);

    QLabel *regCaption = new QLabel(tr("寄存器"), paramRow);
    regCaption->setObjectName(QStringLiteral("keyCaption"));
    paramRowLayout->addWidget(regCaption);

    m_register = new QSpinBox(paramRow);
    m_register->setRange(0x00, 0xFF);
    m_register->setDisplayIntegerBase(16);
    m_register->setPrefix(QStringLiteral("0x"));
    paramRowLayout->addWidget(m_register, 1);
    addWidget(paramRow);

    QGridLayout *grid = addGrid();
    grid->addWidget(newButton(tr("扫描设备"), []() { I2cService::instance()->scan(); }, tr("期望扫出 0x5d"), true), 0, 0);
    grid->addWidget(newButton(tr("读寄存器"), [this]() {
        I2cService::instance()->readRegister(m_address->value(), m_register->value());
    }, tr("TODO(M3)")), 0, 1);

    connect(I2cService::instance(), &I2cService::scanFinished, this,
            [this](const QVector<int> &addresses) {
        QStringList hex;
        for (int a : addresses)
            hex << QStringLiteral("0x%1").arg(a, 2, 16, QLatin1Char('0'));
        // 扫完直接在页首状态行给结论。
        // 不再另加一行 QLabel：那样「就绪 / 尚未扫描」上下两行会各说一半，
        // 用户要自己判断哪行才是当前结果。
        setStatus(hex.isEmpty() ? tr("未发现应答设备")
                                : tr("发现设备: %1").arg(hex.join(QStringLiteral("  "))));
    });
}

HMI_REGISTER_PAGE("i2c", 40, QT_TR_NOOP("I2C"), I2cPage)
