#pragma once

#include "common/models/certification.hpp"
#include "common/net/packet.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace replace::common {

/// Certification graph failure: a lookup that must match exactly one row found
/// none or several, or a table could not be read. Port of the exception a
/// failing `Enumerable.Single` produced in the original, with a clearer message
/// (PRD FR-4 item 6, D-6).
class CertificationError final : public std::runtime_error {
 public:
  explicit CertificationError(const std::string& message) : std::runtime_error(message) {}
};

/// The nine certification tables, exactly as the original's `SELECT` statements
/// return them. Shared by the ODBC loader and the tests, so graph assembly is
/// testable without a database (plan Phase 3, "Test seam").
struct CertificationData final {
  std::vector<models::Module> modules;
  std::vector<models::Content> contents;
  std::vector<models::Division> divisions;
  std::vector<models::Farm> farms;
  std::vector<models::FarmContent> farm_contents;
  std::vector<models::Shard> shards;
  std::vector<models::ServerMachine> machines;
  std::vector<models::ServerBody> bodies;
  std::vector<models::ServerCord> cords;
};

/// Port of `CertificationManager.WriteAcknowledge` over an explicit row set: the
/// nine lists in load order, then the single `0x00` byte that stands for the
/// commented-out security-description flag.
///
/// Free-standing because it is a pure function of the rows, which is exactly how
/// the C# golden fixture was produced (lists in, bytes out).
void write_acknowledge_lists(Packet& packet, const CertificationData& data);

/// Persistence for shard updates, separated from the graph so the update rules
/// can be tested without SQL Server (plan Phase 3, "Fake IShardStore").
class IShardStore {
 public:
  IShardStore() = default;
  IShardStore(const IShardStore&) = delete;
  IShardStore& operator=(const IShardStore&) = delete;
  virtual ~IShardStore() = default;

  /// Port of `UPDATE Shard SET Name = ? WHERE ID = ?`.
  virtual bool update_name(std::uint16_t shard_id, std::string_view name) = 0;

  /// Port of `UPDATE Shard SET MaxUser = ? WHERE ID = ?`.
  virtual bool update_max_user(std::uint16_t shard_id, std::int16_t max_user) = 0;
};

/// Port of `Replace.Certification.CertificationManager`: the loaded graph plus
/// the two shard-update operations.
///
/// Construction performs the whole of the original `Load` except the SQL
/// round-trip: relations, certification resolution, the body-last move, and the
/// `Blue` body state.
class CertificationManager final {
 public:
  /// Builds the graph from already-loaded rows. Throws `CertificationError` when
  /// a required single row is missing or duplicated. An empty table is not an
  /// error; it logs Fatal like the original.
  ///
  /// `module_name` is the original `Load(certificationModuleName)` argument.
  explicit CertificationManager(CertificationData data,
                               std::shared_ptr<IShardStore> shard_store = nullptr,
                               std::string_view module_name = "Certification");

  [[nodiscard]] const std::vector<models::Module>& modules() const noexcept { return data_.modules; }
  [[nodiscard]] const std::vector<models::Content>& contents() const noexcept {
    return data_.contents;
  }
  [[nodiscard]] const std::vector<models::Division>& divisions() const noexcept {
    return data_.divisions;
  }
  [[nodiscard]] const std::vector<models::Farm>& farms() const noexcept { return data_.farms; }
  [[nodiscard]] const std::vector<models::FarmContent>& farm_contents() const noexcept {
    return data_.farm_contents;
  }
  [[nodiscard]] const std::vector<models::Shard>& shards() const noexcept { return data_.shards; }
  [[nodiscard]] const std::vector<models::ServerMachine>& machines() const noexcept {
    return data_.machines;
  }

  /// Server bodies with the certification body moved to the end, as the
  /// original hotfix does (PRD FR-4 item 4).
  [[nodiscard]] const std::vector<models::ServerBody>& bodies() const noexcept {
    return data_.bodies;
  }
  [[nodiscard]] const std::vector<models::ServerCord>& cords() const noexcept { return data_.cords; }

  [[nodiscard]] const models::Module& certification_module() const noexcept {
    return *certification_module_;
  }
  [[nodiscard]] const models::ServerBody& certification_body() const noexcept {
    return *certification_body_;
  }
  [[nodiscard]] const models::ServerMachine& certification_machine() const noexcept {
    return *certification_machine_;
  }

  /// Cords whose `parent_id` is the certification body, in load order.
  [[nodiscard]] const std::vector<models::ServerCord>& certification_cords() const noexcept {
    return certification_cords_;
  }

  /// Mutable access to the certification body's state. The original exposed the
  /// whole body as a settable property; only `state` is ever assigned.
  [[nodiscard]] models::ServerBody& mutable_certification_body() noexcept {
    return *certification_body_;
  }

  /// Port of the `Single(p => p.ID == id)` lookups the handlers perform. Throws
  /// `CertificationError` when the graph holds no such row.
  [[nodiscard]] models::ServerBody& body_by_id(std::uint16_t body_id);
  [[nodiscard]] models::ServerCord& cord_by_id(std::uint32_t cord_id);
  [[nodiscard]] const models::Module& module_by_name(std::string_view name) const;

  /// Port of `UpdateShardName`: unknown shard, blank name, or a name longer than
  /// 32 bytes is rejected without touching the store; the in-memory name changes
  /// only after the store accepts the update.
  [[nodiscard]] bool update_shard_name(std::uint16_t shard_id, std::string_view shard_name);

  /// Port of `UpdateShardMaxUser`: unknown shard or `max_user <= 0` is rejected.
  [[nodiscard]] bool update_shard_max_user(std::uint16_t shard_id, std::int16_t max_user);

  /// Port of `WriteAcknowledge`: the nine lists in load order, then the single
  /// `0x00` byte that stands for the commented-out security-description flag.
  void write_acknowledge(Packet& packet) const;

  /// Returns the shard with `shard_id`, or `nullptr`. Port of `List.Find`.
  [[nodiscard]] models::Shard* find_shard(std::uint16_t shard_id) noexcept;

  /// Replaces the loaded rows with `data`, re-running exactly the steps the
  /// constructor performs (validation, runtime relations, certification
  /// resolution, body-last move, `Blue` state). The manager object itself stays
  /// valid, which is what lets the running protocol server reload its graph: it
  /// holds a reference to this object, so replacing the object would dangle.
  ///
  /// Strong guarantee: the new rows are resolved in a temporary first, so a graph
  /// that fails validation leaves this manager exactly as it was.
  void reload(CertificationData data);

 private:
  /// Removes every `ServerBody` row with `Service = 0` and the cords that named
  /// one, so a preallocated slot is not part of the graph (PRD D-45).
  void drop_bodies_out_of_service();
  void validate_lists() const;
  void apply_runtime_relations();
  void resolve_certification(std::string_view module_name);
  void move_certification_body_last();

  [[nodiscard]] models::Module& single_module_by_name(std::string_view name);

  CertificationData data_;
  std::shared_ptr<IShardStore> shard_store_;
  /// The `Load(certificationModuleName)` argument, kept so `reload` resolves the
  /// same module the constructor did.
  std::string module_name_;

  models::Module* certification_module_ = nullptr;
  models::ServerBody* certification_body_ = nullptr;
  models::ServerMachine* certification_machine_ = nullptr;
  std::vector<models::ServerCord> certification_cords_;
};

}  // namespace replace::common
