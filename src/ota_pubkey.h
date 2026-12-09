// Public half of the firmware signing key (ota_private.pem). Not a secret.
// The clock only accepts a Wi-Fi update signed with the private half.
static const char OTA_PUBLIC_KEY[] =
  "-----BEGIN PUBLIC KEY-----\n"
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE/6OOigo5kMqt8y7rZT4cDX3iEAtl\n"
  "yylXzT2dHDhKqu0ABfxNIkFZIppBXVv/vrOtUp0CKPUVrp3ANgxwWmvBYA==\n"
  "-----END PUBLIC KEY-----\n"
  ;
