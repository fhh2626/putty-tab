/* Test observability/injection of completed values, not a second controller.
 * Implemented only in the test executable. Native worker UI is still used. */
#ifndef PUTTY_PICKER_TEST_H
#define PUTTY_PICKER_TEST_H
bool win_picker_test_identity(struct dlgparam *, int, WinPickerIdentity *);
void win_picker_test_reply(WinApp *, const struct WinPickerResult *);
void win_picker_test_fail_start(bool);
void win_picker_test_fail_next_wait(void);
void win_picker_test_fail_next_wake(void);
bool win_picker_test_failed(void);
HRESULT win_picker_test_file_options(void *, const wchar_t *, int, bool);
#endif
