/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * tls_fixture_pem.h -- shared localhost TLS certificate/key test fixture
 * extracted from test_io_uring_tls.c.
 */
static const char tls_fixture_pem[] =
"-----BEGIN CERTIFICATE-----\n"
"MIIC6DCCAdCgAwIBAgIUW0mHJfFQ1WeTN1y0AYPKQXqqDj8wDQYJKoZIhvcNAQEL\n"
"BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MTIxNTE2NDQ1M1oXDTM2MTIx\n"
"MjE2NDQ1M1owFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF\n"
"AAOCAQ8AMIIBCgKCAQEAs0Nw+MY72rjUt9i5W5nYSI3ghhCSv9Z2X5nTU5YKIcU1\n"
"G3+N3qZ2R+67TP/uQu+glI+pe2INEMUg3Q8fYOe7FmWrm5wkzj68X0dyXBUYA5bh\n"
"m5oNRe/8pLVkk+o+QH5DgoFpvumjCc8DS8irlF6mhsBTh6iG5NnYNf9yC8+gO/fM\n"
"2hNTC1weGp1KPUbVZGfyXBco0BMZppQAKdZZAvzh5ksOx+JXYzDDTAh43i8WeyaH\n"
"FxjxHtGkG07dGwtDcJAezNuhi8xAqS1kyTJ1OB7ycO0juBVO9keUpZvfm9ZczW4g\n"
"SJXlpFP31AoaaZlUgVkstuuh8qOXcDNNbComDkjzrwIDAQABozIwMDAdBgNVHQ4E\n"
"FgQUK4J0846679xcLvtO9xDEFOaxDl4wDwYDVR0TAQH/BAUwAwEB/zANBgkqhkiG\n"
"9w0BAQsFAAOCAQEACYY59kDaiaiI4XVHhYC/taT6MdBm9/guNjikdDEYG07M+ffq\n"
"DXJCEoqJxBggIsAdHYJaLiytzQVgt5/+XoZlNGMtEZ3Mc0MIH7gr0xP7P1MURriP\n"
"6z7+bRqZB3K6a2AgmJvacH9CAlTsEFoVCvwe0oEI6E/GBpCnG+hkapawF+cD/fON\n"
"gLf8LIK8m7uhOts1NjCbpJdmuc1yjcvaNHUXvGRAhrk/IkWgAvmCcyXaappTDXGs\n"
"KVDtYTRvuyMhDmDNBgzAudmRiiWsDu+7UhnwRY1cRuaUg/Z6fcOWc5tWYOxNqM2w\n"
"lH7OWvN/964CtSHGvDDXSvGwF/J7yEJ/+RRneQ==\n"
"-----END CERTIFICATE-----\n"
"-----BEGIN PRIVATE KEY-----\n"
"MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCzQ3D4xjvauNS3\n"
"2LlbmdhIjeCGEJK/1nZfmdNTlgohxTUbf43epnZH7rtM/+5C76CUj6l7Yg0QxSDd\n"
"Dx9g57sWZaubnCTOPrxfR3JcFRgDluGbmg1F7/yktWST6j5AfkOCgWm+6aMJzwNL\n"
"yKuUXqaGwFOHqIbk2dg1/3ILz6A798zaE1MLXB4anUo9RtVkZ/JcFyjQExmmlAAp\n"
"1lkC/OHmSw7H4ldjMMNMCHjeLxZ7JocXGPEe0aQbTt0bC0NwkB7M26GLzECpLWTJ\n"
"MnU4HvJw7SO4FU72R5Slm9+b1lzNbiBIleWkU/fUChppmVSBWSy266Hyo5dwM01s\n"
"KiYOSPOvAgMBAAECggEAAWtsTpwLR00lahtORHpwawqsl4M0Fk7VeyZVtRjAFcph\n"
"BEm7TuMUlrc+RnrUYTVSmTqWBgMdxV86RmXjQrozEhdWB5Jx/CwlA8AmGLKWERk1\n"
"yiyrJD2lS4ygMketnIcjc7ogo0FoaCB6jzQUn8UsHm8RekaMYu2St8LBHXTUeQUW\n"
"9lYTRp/ei06/xJT5dm2FS5ns6fOfednXbLCiUiyX5kngyHu7QNbz+2BKFiXaWORu\n"
"jkCb71fE0MchiQy65+BO1yNyn4zbrZappiJNTewQee1NunM5pyPczNzUt2C6fen9\n"
"zH3vaM4yGsiK0wJh231nitWZlxDw40An7UIXq878+QKBgQDbp8M2drJp0wkb9BKy\n"
"kPl5ul0QyU7NU2qaOQhURxSrJGSGPgSBmHaT0c0WB7b6g+MkfYg5bZe5ux5Fz9qm\n"
"McpfDCIRnVbwwds6oVk8H/jThTPwo/+W2GshAA3I5P6eMDZb2PbDkbuqSLW9uCbF\n"
"RaWR39VafOb4nLjJG7GcYuAyJQKBgQDQ7L7K2SdmwEguna10gg1vsWb5AwyYi7rF\n"
"3QurjJjDZMjnEMPSjPfuNIyLj/ahw5SNLPe3OQSQ06NdfluMqy7z0Vp7NzkFseGV\n"
"ySrjKD6WSwfMG//3EsFaIgmcSKCQbKPunh5xHx8Bl9XJ7IlQpxovr45snmpE9X3h\n"
"1CkojAJEQwKBgGPBHZunbkE3EST7xF4KDvJkW42bDsmav4gIrKqxmUZcAbchhSRh\n"
"3EAngK8nk8bTjJ1u0SXbipNT0ly8F71wUUq3FOXRAcHXGDvZONBgaL2O+daodBPK\n"
"d2SGRLxemu+2T4mI0BBjJ8oeuULO1fSzO40zDQ7KOI7hhd33UMMH+G9tAoGBAJQr\n"
"gvh736zIq6ib3Rtm7L6NE1mA5xr85h5TsWYd1W2l+bGeOzMFFQTUMeT82c5J1f31\n"
"qU1BW9KWtiKlbaoq8aarkD8YoBFA4ZsIS6lErnaKieIg7Xy9yXDx+NzkyTMESZL+\n"
"gtp5VtUbaNzHK2+Ow0yUdi7kfrufW4Kgo/wEp8rfAoGAJz71Jm3Ng2XdNjS/y5at\n"
"6V7FB4gGrxhUUyVG3wkn6cIVfJzrx1VOzgZ214cUgySybrlA+xiNr+MDHzL28GBM\n"
"ps0PLEhBiEOfT27IQqy2WBuUEdxpwVGZd3FiYK1g3yXBc4qnyB1rDArVtrxweR8T\n"
"Wr4pEumP9G4YNhaOCSajIt4=\n"
"-----END PRIVATE KEY-----\n";

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
