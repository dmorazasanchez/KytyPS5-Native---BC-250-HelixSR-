/* GNU/Linux x86-64: link these math calls to the stable glibc ABI. */
extern float compat_sqrtf(float x);
__asm__(".symver compat_sqrtf,sqrtf@GLIBC_2.2.5");
float __wrap_sqrtf(float x) { return compat_sqrtf(x); }
extern float compat_acosf(float x);
__asm__(".symver compat_acosf,acosf@GLIBC_2.2.5");
float __wrap_acosf(float x) { return compat_acosf(x); }
extern float compat_asinf(float x);
__asm__(".symver compat_asinf,asinf@GLIBC_2.2.5");
float __wrap_asinf(float x) { return compat_asinf(x); }
extern float compat_atan2f(float x, float y);
__asm__(".symver compat_atan2f,atan2f@GLIBC_2.2.5");
float __wrap_atan2f(float x, float y) { return compat_atan2f(x, y); }
extern float compat_log10f(float x);
__asm__(".symver compat_log10f,log10f@GLIBC_2.2.5");
float __wrap_log10f(float x) { return compat_log10f(x); }
extern double compat_remainder(double x, double y);
__asm__(".symver compat_remainder,remainder@GLIBC_2.2.5");
double __wrap_remainder(double x, double y) { return compat_remainder(x, y); }
extern double compat_cosh(double x);
__asm__(".symver compat_cosh,cosh@GLIBC_2.2.5");
double __wrap_cosh(double x) { return compat_cosh(x); }
extern double compat_sinh(double x);
__asm__(".symver compat_sinh,sinh@GLIBC_2.2.5");
double __wrap_sinh(double x) { return compat_sinh(x); }
