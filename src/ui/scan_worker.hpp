#pragma once

#include "core/dump_book.hpp"
#include "core/scanner.hpp"
#include "core/structure.hpp"
#include "core/value_codec.hpp"

#include <QObject>

#include <atomic>
#include <mutex>
#include <optional>
#include <string>

namespace gamex {

class ScanWorker : public QObject {
  Q_OBJECT

public:
  ScanWorker(Scanner *scanner, ScanQuery query, bool refine,
             std::atomic<bool> *cancel, ScanStatus *status,
             std::mutex *status_mutex,
             std::optional<StructureTemplate> structure = std::nullopt);

  // Відсів формулою M1–M4 у фоні (не блокує UI).
  ScanWorker(Scanner *scanner, ProcessMemory *memory, DumpBook *dumps,
             ValueType type, Endian endian, std::string formula,
             std::atomic<bool> *cancel, ScanStatus *status,
             std::mutex *status_mutex);

public slots:
  void start();

signals:
  void progress(qulonglong scanned, qulonglong total);
  void completed();

private:
  Scanner *scanner_ = nullptr;
  ProcessMemory *memory_ = nullptr;
  DumpBook *dumps_ = nullptr;
  ScanQuery query_;
  bool refine_ = false;
  bool formula_mode_ = false;
  ValueType formula_type_ = ValueType::Int32;
  Endian formula_endian_ = Endian::Little;
  std::string formula_;
  std::atomic<bool> *cancel_ = nullptr;
  ScanStatus *status_ = nullptr;
  std::mutex *status_mutex_ = nullptr;
  std::optional<StructureTemplate> structure_;
};

} // namespace gamex
