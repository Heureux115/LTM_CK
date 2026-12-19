#include "server/services/password.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_password_validate_input(void) {
    printf("1. test_password_validate_input: kiểm tra ràng buộc độ dài và ký tự... ");

    assert(password_validate_input(NULL, 10) == PASSWORD_INVALID_ARGUMENT);
    assert(password_validate_input("1234567", 7) == PASSWORD_TOO_SHORT);
    assert(password_validate_input("", 0) == PASSWORD_TOO_SHORT);

    char long_pw[130];
    memset(long_pw, 'a', sizeof(long_pw));
    assert(password_validate_input(long_pw, 129) == PASSWORD_TOO_LONG);

    /* Mật khẩu chứa ký tự NUL ở giữa */
    char nul_pw[] = "pass\0word123";
    assert(password_validate_input(nul_pw, 11) == PASSWORD_CONTAINS_NUL);

    /* Biên chuẩn: 8 byte và 128 byte */
    assert(password_validate_input("12345678", 8) == PASSWORD_OK);
    char exact_128[128];
    memset(exact_128, 'x', 128);
    assert(password_validate_input(exact_128, 128) == PASSWORD_OK);

    printf("PASS\n");
}

static void test_password_hash_and_verify_success(void) {
    printf("2. test_password_hash_and_verify_success: băm Argon2id và xác thực đúng... ");

    char hash[CHAT_PASSWORD_HASH_BYTES];
    memset(hash, 0, sizeof(hash));

    const char *pw = "SecureP@ssw0rd2026!";
    size_t pw_len = strlen(pw);

    PasswordResult hash_res = password_hash(pw, pw_len, hash, sizeof(hash));
    assert(hash_res == PASSWORD_OK);

    /* Chuỗi hash phải có tiền tố $argon2id$ */
    assert(strncmp(hash, "$argon2id$", 10) == 0);
    assert(strlen(hash) > 20);

    /* Xác thực lại với chính mật khẩu đó */
    PasswordResult verify_res = password_verify(hash, pw, pw_len);
    assert(verify_res == PASSWORD_OK);

    printf("PASS\n");
}

static void test_password_verify_wrong_password(void) {
    printf("3. test_password_verify_wrong_password: từ chối mật khẩu không khớp... ");

    char hash[CHAT_PASSWORD_HASH_BYTES];
    const char *pw = "CorrectHorseBattery99!";
    assert(password_hash(pw, strlen(pw), hash, sizeof(hash)) == PASSWORD_OK);

    const char *wrong_pw1 = "IncorrectHorseBattery99!";
    assert(password_verify(hash, wrong_pw1, strlen(wrong_pw1)) == PASSWORD_VERIFY_FAILED);

    const char *wrong_pw2 = "CorrectHorseBattery98!";
    assert(password_verify(hash, wrong_pw2, strlen(wrong_pw2)) == PASSWORD_VERIFY_FAILED);

    printf("PASS\n");
}

static void test_password_verify_tampered_or_invalid_hash(void) {
    printf("4. test_password_verify_tampered_or_invalid_hash: xử lý hash hỏng hoặc rỗng... ");

    char hash[CHAT_PASSWORD_HASH_BYTES];
    const char *pw = "StrongPassphrase#42";
    assert(password_hash(pw, strlen(pw), hash, sizeof(hash)) == PASSWORD_OK);

    /* Sửa đổi ký tự cuối của chuỗi hash hợp lệ */
    size_t len = strlen(hash);
    assert(len > 5);
    hash[len - 2] = (hash[len - 2] == 'A') ? 'B' : 'A';
    assert(password_verify(hash, pw, strlen(pw)) == PASSWORD_VERIFY_FAILED);

    /* Hash rỗng */
    assert(password_verify("", pw, strlen(pw)) == PASSWORD_VERIFY_FAILED);

    /* Hash NULL */
    assert(password_verify(NULL, pw, strlen(pw)) == PASSWORD_INVALID_ARGUMENT);

    printf("PASS\n");
}

static void test_password_hash_invalid_arguments(void) {
    printf("5. test_password_hash_invalid_arguments: buffer quá nhỏ hoặc tham số NULL... ");

    char small_buffer[64];
    const char *pw = "ValidPassword123";

    /* Buffer nhỏ hơn kích thước chuẩn crypto_pwhash_STRBYTES (128) */
    assert(password_hash(pw, strlen(pw), small_buffer, sizeof(small_buffer)) == PASSWORD_INVALID_ARGUMENT);

    /* Con trỏ NULL */
    char hash[CHAT_PASSWORD_HASH_BYTES];
    assert(password_hash(NULL, 10, hash, sizeof(hash)) == PASSWORD_INVALID_ARGUMENT);
    assert(password_hash(pw, strlen(pw), NULL, sizeof(hash)) == PASSWORD_INVALID_ARGUMENT);

    printf("PASS\n");
}

static void test_password_wipe(void) {
    printf("6. test_password_wipe: xóa sạch bộ nhớ nhạy cảm bằng sodium_memzero... ");

    char sensitive[64];
    memset(sensitive, 'S', sizeof(sensitive));

    password_wipe(sensitive, sizeof(sensitive));

    for (size_t i = 0; i < sizeof(sensitive); ++i) {
        assert(sensitive[i] == 0);
    }

    /* Kiểm tra NULL và length = 0 không gây crash */
    password_wipe(NULL, 0);
    password_wipe(sensitive, 0);

    printf("PASS\n");
}

int main(void) {
    printf("=== Chạy kiểm thử Module Password Hashing (Argon2id - libsodium) ===\n");
    test_password_validate_input();
    test_password_hash_and_verify_success();
    test_password_verify_wrong_password();
    test_password_verify_tampered_or_invalid_hash();
    test_password_hash_invalid_arguments();
    test_password_wipe();
    printf("=== Hoàn tất: 6/6 test cases của Module Password Hashing thành công! ===\n");
    return 0;
}
