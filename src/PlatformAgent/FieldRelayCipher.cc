#include "FieldRelayCipher.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cstring>
#include <memory>

namespace mskdsp::platformagent {
namespace {
constexpr int kTagBytes = 16;
using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
const unsigned char *Bytes(std::string_view data) {
  return reinterpret_cast<const unsigned char *>(data.data());
}
}  // namespace

FieldRelayCipher::~FieldRelayCipher() {
  OPENSSL_cleanse(key_.data(), key_.size());
}

bool FieldRelayCipher::Init(std::string_view verifier, std::string_view device, std::string_view direction,
                            std::string_view tunnel, std::string_view dspNonce, std::string_view platformNonce) {
  if (initialized_ || failed_ || verifier.size() != 64 || device.empty() || device.contains('\n') ||
      tunnel.contains('\n') || (direction != "platform" && direction != "dsp") ||
      dspNonce.size() != kRelayNonceBytes || platformNonce.size() != kRelayNonceBytes) return false;
  std::string label("mskdsp.field-relay.v1\n");
  label.append(device).append("\n").append(direction).append("\n").append(tunnel).append("\n");
  label.append(dspNonce).append(platformNonce);
  unsigned int length = 0;
  initialized_ = HMAC(EVP_sha256(), verifier.data(), static_cast<int>(verifier.size()), Bytes(label),
                      label.size(), key_.data(), &length) != nullptr && length == key_.size();
  return initialized_;
}

bool FieldRelayCipher::Begin(Iv &iv) {
  if (!initialized_ || failed_ || sequence_ >= (uint64_t{1} << 32)) return false;
  // 未完成认证、序列化或解析的流不能再次使用同一密钥和序号。
  failed_ = true;
  for (std::size_t i = 0; i < 8; ++i)
    iv[11 - i] = static_cast<unsigned char>(sequence_ >> (8 * i));
  ++sequence_;
  return true;
}

bool FieldRelayCipher::Seal(const google::protobuf::MessageLite &message, std::string *sealed) {
  Iv iv{};
  if (!Begin(iv)) return false;
  std::string plain;
  if (message.ByteSizeLong() > kRelayPacketBytes - kTagBytes ||
      !message.SerializeToString(&plain) || plain.empty()) return false;
  CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  int count = 0, tail = 0;
  const auto size = static_cast<int>(plain.size());
  sealed->resize(plain.size() + kTagBytes);
  auto *out = reinterpret_cast<unsigned char *>(sealed->data());
  if (!context || EVP_EncryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, key_.data(), iv.data()) != 1 ||
      EVP_EncryptUpdate(context.get(), out, &count, Bytes(plain), size) != 1 || count != size ||
      EVP_EncryptFinal_ex(context.get(), out + count, &tail) != 1 || tail != 0 ||
      EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_GET_TAG, kTagBytes, out + count) != 1) return false;
  failed_ = false;
  return true;
}

bool FieldRelayCipher::Open(std::string_view sealed, google::protobuf::MessageLite *message) {
  Iv iv{};
  if (!Begin(iv) || sealed.size() <= kTagBytes || sealed.size() > kRelayPacketBytes) return false;
  const auto size = static_cast<int>(sealed.size() - kTagBytes);
  std::array<unsigned char, kTagBytes> tag{};
  std::memcpy(tag.data(), sealed.data() + size, tag.size());
  CipherContext context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  int count = 0, tail = 0;
  std::string plain(sealed.size(), '\0');
  auto *out = reinterpret_cast<unsigned char *>(plain.data());
  if (!context || EVP_DecryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, key_.data(), iv.data()) != 1 ||
      EVP_DecryptUpdate(context.get(), out, &count, Bytes(sealed), size) != 1 || count != size ||
      EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG, kTagBytes, tag.data()) != 1 ||
      EVP_DecryptFinal_ex(context.get(), out + count, &tail) != 1 || tail != 0 ||
      !message->ParseFromArray(plain.data(), size)) return false;
  failed_ = false;
  return true;
}
}  // namespace mskdsp::platformagent
