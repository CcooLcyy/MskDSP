#include "BackupCipher.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>

namespace mskdsp::backup {
namespace {
using Bytes = unsigned char;
using CipherPtr = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
constexpr std::size_t kTag = 16;
constexpr std::size_t kNonce = 12;
struct Key {
  std::array<Bytes, 32> value{};
  ~Key() { OPENSSL_cleanse(value.data(), value.size()); }
};
const Bytes *Data(std::string_view value) {
  return reinterpret_cast<const Bytes *>(value.data());
}
std::string Hex(const Bytes *bytes, std::size_t count) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string text(count * 2, '0');
  for (size_t i = 0; i < count; ++i) {
    text[2 * i] = digits[bytes[i] >> 4];
    text[2 * i + 1] = digits[bytes[i] & 15];
  }
  return text;
}
grpc::Status CipherFailure() {
  return {grpc::StatusCode::INTERNAL, "备份密码组件暂不可用"};
}
grpc::Status InvalidPackage() {
  return {grpc::StatusCode::DATA_LOSS, "恢复包不完整、已损坏或与目标设备不匹配"};
}
bool IsRestoreHeader(const rpc::BackupHeader &header) {
  if (!header.has_restore()) return false;
  const auto &selection = header.restore();
  if (!selection.has_scope_mask()) return header.purpose() == "restore";
  return header.purpose() == "restore-scoped" && RestoreScope::Selected(selection.scope_mask()).valid();
}
bool Mac(const void *key, int keySize, std::string_view data, Key *output) {
  unsigned int size = 0;
  return HMAC(EVP_sha256(), key, keySize, Data(data), data.size(), output->value.data(), &size) != nullptr &&
         size == output->value.size();
}
bool Derive(const BackupIdentity &id, std::string_view purpose, Key *key) {
  if (id.device_id.empty() || id.token.empty()) return false;
  std::string verifier;
  if (!BackupDigest(id.token, &verifier).ok()) return false;
  const auto label = "mskdsp/config-backup/v1/" + std::string(purpose) + "/" + id.device_id;
  const bool ok = Mac(verifier.data(), static_cast<int>(verifier.size()), label, key);
  OPENSSL_cleanse(verifier.data(), verifier.size());
  return ok;
}
grpc::Status Interrupted() {
  return {grpc::StatusCode::CANCELLED, "备份发送已中断"};
}
}  // namespace

grpc::Status BackupDigest(std::string_view payload, std::string *digest) {
  Key bytes;
  unsigned int count = 0;
  if (EVP_Digest(payload.data(), payload.size(), bytes.value.data(), &count, EVP_sha256(), nullptr) != 1 ||
      count != bytes.value.size()) return CipherFailure();
  *digest = Hex(bytes.value.data(), count);
  return grpc::Status::OK;
}

grpc::Status RandomChallenge(std::string *challenge) {
  std::array<Bytes, 16> bytes{};
  if (RAND_bytes(bytes.data(), bytes.size()) != 1) return CipherFailure();
  *challenge = Hex(bytes.data(), bytes.size());
  return grpc::Status::OK;
}

grpc::Status WriteEncrypted(const BackupIdentity &id, const Snapshot &snapshot, rpc::BackupHeader header,
                            const FrameSink &send) {
  if (snapshot.payload.empty() || snapshot.payload.size() > kMaxSnapshotBytes ||
      snapshot.sha256.size() != 64 || (header.purpose() == "upload" ? header.has_restore() : !IsRestoreHeader(header)))
    return {grpc::StatusCode::INVALID_ARGUMENT, "配置快照长度、摘要或传输用途无效"};
  Key key;
  std::array<Bytes, kNonce> nonce{};
  if (!Derive(id, header.purpose(), &key) || RAND_bytes(nonce.data(), nonce.size()) != 1) return CipherFailure();
  header.set_device_id(id.device_id);
  header.set_nonce(nonce.data(), nonce.size());
  header.set_sha256(snapshot.sha256);
  header.set_byte_count(snapshot.payload.size());
  header.set_schema_version(snapshot.schema_version);
  header.set_address_state(snapshot.address_state);
  header.set_device_state(snapshot.device_state);
  header.set_section_count(snapshot.section_count);
  rpc::BackupFrame frame;
  if (!header.SerializeToString(frame.mutable_header()) || frame.header().size() > kHeaderBytes)
    return {grpc::StatusCode::INVALID_ARGUMENT, "备份头编码失败或过长"};
  CipherPtr cipher(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  int produced = 0;
  if (!cipher || EVP_EncryptInit_ex(cipher.get(), EVP_aes_256_gcm(), nullptr, key.value.data(), nonce.data()) != 1 ||
      EVP_EncryptUpdate(cipher.get(), nullptr, &produced, Data(frame.header()), static_cast<int>(frame.header().size())) != 1)
    return CipherFailure();
  if (!send(frame)) return Interrupted();
  frame.clear_header();
  // 逐帧加密，设备内存中不再复制一份完整大包。
  for (size_t offset = 0; offset < snapshot.payload.size();) {
    const auto size = std::min(kFrameBytes, snapshot.payload.size() - offset);
    auto *chunk = frame.mutable_data();
    chunk->resize(size + EVP_MAX_BLOCK_LENGTH);
    if (EVP_EncryptUpdate(cipher.get(), reinterpret_cast<Bytes *>(chunk->data()), &produced,
                          Data(snapshot.payload) + offset, static_cast<int>(size)) != 1 ||
        produced != static_cast<int>(size)) return CipherFailure();
    chunk->resize(size);
    if (!send(frame)) return Interrupted();
    offset += size;
  }
  std::array<Bytes, EVP_MAX_BLOCK_LENGTH> final{};
  std::array<Bytes, kTag> tag{};
  if (EVP_EncryptFinal_ex(cipher.get(), final.data(), &produced) != 1 || produced != 0 ||
      EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_GCM_GET_TAG, kTag, tag.data()) != 1) return CipherFailure();
  frame.set_data(tag.data(), tag.size());
  return send(frame) ? grpc::Status::OK : Interrupted();
}

grpc::Status ReadRestore(const BackupIdentity &id, const FrameSource &read,
                         rpc::BackupHeader *header, std::string *payload) {
  payload->clear();
  rpc::BackupFrame frame;
  if (!read(&frame) || frame.header().empty() || frame.header().size() > kHeaderBytes || !frame.data().empty() ||
      !header->ParseFromString(frame.header()) || !IsRestoreHeader(*header) ||
      header->device_id() != id.device_id ||
      header->restore().target_device_id() != id.device_id || !header->base_id().empty() ||
      header->source_sn().empty() || header->source_sn().size() > 128 ||
      header->target_sn().empty() || header->target_sn().size() > 128 ||
      header->nonce().size() != kNonce || (header->schema_version() != 1 && header->schema_version() != 2) ||
      header->sha256().size() != 64 || header->byte_count() == 0 || header->byte_count() > kMaxSnapshotBytes)
    return InvalidPackage();
  Key key;
  CipherPtr cipher(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  int produced = 0;
  // 原始头可能有等价的多种线格式，认证前不重新序列化。
  if (!Derive(id, header->purpose(), &key) || !cipher ||
      EVP_DecryptInit_ex(cipher.get(), EVP_aes_256_gcm(), nullptr, key.value.data(), Data(header->nonce())) != 1 ||
      EVP_DecryptUpdate(cipher.get(), nullptr, &produced, Data(frame.header()), static_cast<int>(frame.header().size())) != 1)
    return CipherFailure();

  const auto size = static_cast<std::size_t>(header->byte_count());
  std::string candidate;
  std::array<Bytes, kTag> tag{};
  std::size_t offset = 0;
  std::size_t tagSize = 0;
  while (read(&frame)) {
    const auto &chunk = frame.data();
    if (!frame.header().empty() || chunk.empty() || chunk.size() > kFrameBytes ||
        chunk.size() > size - offset + kTag - tagSize) return InvalidPackage();
    const auto count = std::min(chunk.size(), size - offset);
    if (count) {
      candidate.resize(offset + count + EVP_MAX_BLOCK_LENGTH);
      if (EVP_DecryptUpdate(cipher.get(), reinterpret_cast<Bytes *>(candidate.data()) + offset,
                            &produced, Data(chunk), static_cast<int>(count)) != 1 ||
          produced != static_cast<int>(count)) return InvalidPackage();
      offset += count;
    }
    if (chunk.size() > count) {
      std::memcpy(tag.data() + tagSize, Data(chunk) + count, chunk.size() - count);
      tagSize += chunk.size() - count;
    }
  }
  std::array<Bytes, EVP_MAX_BLOCK_LENGTH> final{};
  if (offset != size || tagSize != kTag ||
      EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_GCM_SET_TAG, kTag, tag.data()) != 1 ||
      EVP_DecryptFinal_ex(cipher.get(), final.data(), &produced) != 1 || produced != 0)
    return InvalidPackage();
  candidate.resize(size);
  std::string digest;
  if (!BackupDigest(candidate, &digest).ok() || digest != header->sha256()) return InvalidPackage();
  payload->swap(candidate);
  return grpc::Status::OK;
}

grpc::Status PermitMac(const BackupIdentity &id, std::string_view confirmation, std::string *mac) {
  Key key, result;
  if (!Derive(id, "permit", &key) ||
      !Mac(key.value.data(), static_cast<int>(key.value.size()), confirmation, &result))
    return CipherFailure();
  mac->assign(reinterpret_cast<const char *>(result.value.data()), result.value.size());
  return grpc::Status::OK;
}

grpc::Status VerifyPermit(const BackupIdentity &id, const rpc::RestorePermit &permit,
                          rpc::RestoreConfirmation *confirmation) {
  std::string expected;
  if (permit.confirmation().empty() || permit.confirmation().size() > kHeaderBytes ||
      permit.mac().size() != 32 || !PermitMac(id, permit.confirmation(), &expected).ok() ||
      CRYPTO_memcmp(expected.data(), permit.mac().data(), expected.size()) != 0 ||
      !confirmation->ParseFromString(permit.confirmation()) || !confirmation->confirmed() ||
      !confirmation->has_selection() || confirmation->selection().target_device_id() != id.device_id)
    return {grpc::StatusCode::PERMISSION_DENIED, "恢复操作未确认或平台许可无效"};
  return grpc::Status::OK;
}
}  // namespace mskdsp::backup
