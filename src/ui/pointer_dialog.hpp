#pragma once

#include "core/pointer_scan.hpp"
#include "core/process_memory.hpp"

#include <QDialog>

#include <atomic>
#include <vector>

class QLabel;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QThread;

namespace gamex {

class PointerDialog : public QDialog {
  Q_OBJECT

public:
  PointerDialog(ProcessMemory *memory, std::uintptr_t target,
                QWidget *parent = nullptr);
  ~PointerDialog() override;

  const std::vector<PointerPath> &selected_paths() const { return selected_; }

private:
  void run_scan();
  void on_scan_finished(PointerScanStatus status,
                        std::vector<PointerPath> paths);
  void accept_selection();
  void set_scanning(bool busy);

  ProcessMemory *memory_ = nullptr;
  std::uintptr_t target_ = 0;
  QSpinBox *depth_ = nullptr;
  QPushButton *scan_button_ = nullptr;
  QLabel *status_label_ = nullptr;
  QTableWidget *table_ = nullptr;
  QThread *scan_thread_ = nullptr;
  std::atomic<bool> cancel_{false};
  bool scanning_ = false;
  std::vector<PointerPath> paths_;
  std::vector<PointerPath> selected_;
};

} // namespace gamex
