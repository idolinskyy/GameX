#include "ui/pointer_dialog.hpp"

#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QMetaObject>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QThread>
#include <QVBoxLayout>

namespace gamex {

PointerDialog::PointerDialog(ProcessMemory *memory, std::uintptr_t target,
                             QWidget *parent)
    : QDialog(parent), memory_(memory), target_(target) {
  setWindowTitle("Пошук статичних вказівників");
  resize(820, 480);

  auto *hint = new QLabel(
      QString("Ціль: 0x%1. Шукаємо лише адреси в модулях (статичні). "
              "Динамічний вказівник, який ніде не збережений у модулі, цим "
              "пошуком не знайти.")
          .arg(static_cast<qulonglong>(target), 0, 16),
      this);
  hint->setWordWrap(true);

  depth_ = new QSpinBox(this);
  depth_->setRange(1, kMaxPointerDepth);
  depth_->setValue(2);
  depth_->setPrefix("глибина ");

  scan_button_ = new QPushButton("Шукати", this);
  status_label_ = new QLabel(this);
  status_label_->setWordWrap(true);

  table_ = new QTableWidget(this);
  table_->setColumnCount(2);
  table_->setHorizontalHeaderLabels({"Прив'язка", "Адреса"});
  table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
  table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table_->verticalHeader()->setVisible(false);
  table_->horizontalHeader()->setStretchLastSection(true);
  table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);

  auto *buttons =
      new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
  connect(scan_button_, &QPushButton::clicked, this, &PointerDialog::run_scan);
  connect(buttons, &QDialogButtonBox::accepted, this,
          &PointerDialog::accept_selection);
  connect(buttons, &QDialogButtonBox::rejected, this, [this] {
    cancel_.store(true);
    reject();
  });
  connect(table_, &QTableWidget::itemDoubleClicked, this,
          [this](QTableWidgetItem *) { accept_selection(); });

  auto *top = new QHBoxLayout();
  top->addWidget(depth_);
  top->addWidget(scan_button_);
  top->addStretch();

  auto *layout = new QVBoxLayout(this);
  layout->addWidget(hint);
  layout->addLayout(top);
  layout->addWidget(status_label_);
  layout->addWidget(table_);
  layout->addWidget(buttons);
}

PointerDialog::~PointerDialog() {
  cancel_.store(true);
  if (scan_thread_ != nullptr && scan_thread_->isRunning()) {
    scan_thread_->wait(8000);
  }
}

void PointerDialog::set_scanning(bool busy) {
  scanning_ = busy;
  scan_button_->setEnabled(!busy);
  depth_->setEnabled(!busy);
  if (busy) {
    status_label_->setText("Пошук…");
  }
}

void PointerDialog::run_scan() {
  if (memory_ == nullptr || scanning_) {
    return;
  }
  cancel_.store(false);
  set_scanning(true);

  const int depth = depth_->value();
  ProcessMemory *memory = memory_;
  const std::uintptr_t target = target_;
  std::atomic<bool> *cancel = &cancel_;

  auto *thread = QThread::create([memory, target, depth, cancel, this]() {
    PointerScanner scanner(*memory);
    ScanControl control = [cancel](std::uint64_t, std::uint64_t) {
      return cancel == nullptr || !cancel->load();
    };
    const PointerScanStatus status = scanner.scan(target, depth, control);
    std::vector<PointerPath> paths = scanner.paths();
    QMetaObject::invokeMethod(
        this,
        [this, status, paths = std::move(paths)]() mutable {
          on_scan_finished(status, std::move(paths));
        },
        Qt::QueuedConnection);
  });
  scan_thread_ = thread;
  connect(thread, &QThread::finished, this, [this, thread] {
    if (scan_thread_ == thread) {
      scan_thread_ = nullptr;
    }
  });
  connect(thread, &QThread::finished, thread, &QObject::deleteLater);
  thread->start();
}

void PointerDialog::on_scan_finished(PointerScanStatus status,
                                     std::vector<PointerPath> paths) {
  set_scanning(false);
  paths_ = std::move(paths);
  table_->setRowCount(static_cast<int>(paths_.size()));
  for (int row = 0; row < table_->rowCount(); ++row) {
    const PointerPath &path = paths_[static_cast<std::size_t>(row)];
    table_->setItem(
        row, 0,
        new QTableWidgetItem(
            QString::fromStdString(format_pointer_path(path))));
    table_->setItem(row, 1,
                    new QTableWidgetItem(QString("0x%1").arg(
                        static_cast<qulonglong>(path.resolved), 0, 16)));
  }
  if (!status.ok) {
    status_label_->setText(QString::fromStdString(status.message));
    QMessageBox::warning(this, "GameX", QString::fromStdString(status.message));
    return;
  }
  if (!status.message.empty()) {
    status_label_->setText(QString::fromStdString(status.message));
    QMessageBox::information(this, "GameX",
                             QString::fromStdString(status.message));
  } else {
    status_label_->setText(QString("Знайдено шляхів: %1")
                               .arg(static_cast<qulonglong>(paths_.size())));
  }
}

void PointerDialog::accept_selection() {
  if (scanning_) {
    return;
  }
  selected_.clear();
  for (const QTableWidgetSelectionRange &range : table_->selectedRanges()) {
    for (int row = range.topRow(); row <= range.bottomRow(); ++row) {
      if (row >= 0 && static_cast<std::size_t>(row) < paths_.size()) {
        selected_.push_back(paths_[static_cast<std::size_t>(row)]);
      }
    }
  }
  if (selected_.empty() && table_->currentRow() >= 0 &&
      static_cast<std::size_t>(table_->currentRow()) < paths_.size()) {
    selected_.push_back(paths_[static_cast<std::size_t>(table_->currentRow())]);
  }
  if (selected_.empty()) {
    return;
  }
  accept();
}

} // namespace gamex
