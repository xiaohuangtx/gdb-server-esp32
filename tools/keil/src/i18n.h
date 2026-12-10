#ifndef I18N_H
#define I18N_H

#include <cstddef>
#include <initializer_list>
#include <string>

/**
 * The driver's texts (settings dialog, messages) in several languages. The
 * texts themselves are in i18n.cc (UTF-8); a language is added there, see the
 * note at the top.
 */
namespace i18n {

enum Text {
    // Dialog labels
    kDebuggerGroup,
    kAddressLabel,
    kScan,
    kTest,
    kPortLabel,
    kScanHint,
    kResetOnStart,
    kRttPrintf,
    kFlashGroup,
    kEraseAll,
    kProgram,
    kVerify,
    kResetRun,
    kFlashNote,
    kLanguageLabel,
    kOk,
    kCancel,
    kUploadAlgorithm,

    // Messages; {0}, {1}: arguments of Format
    kTestHint,
    kEnterAddress,
    kCannotConnect,      // {0} host:port, {1} error
    kNotGdbServer,       // {0} host
    kNoExtensions,
    kMonitorInfoFailed,  // {0} " (reply)" or nothing
    kConnected,          // {0} host:port
    kConnecting,
    kScanning,
    kNoDebugger,
    kFoundOne,
    kFoundMany,  // {0} count
    kBadAddress,
    kBadPort,

    // Upload algorithm (settings dialog)
    kChooseAlgorithm,
    kStoreProjectAlgorithm,   // {0} host
    kProjectAlgorithmUnusable,
    kStore,
    kOtherFile,
    kNoProjectFile,    // {0} what µVision gave
    kNoProjectDevice,  // {0} project file
    kNoProjectAlgorithm,
    kProjectAlgorithmMissing,  // {0} the algorithm as the project names it
    kAlgorithmFiles,
    kAllFiles,
    kCannotReadFile,        // {0} file
    kNotAnAlgorithm,        // {0} file, {1} why
    kAlgorithmSummary,      // {0} file, {1} description, {2} flash start, {3} size, {4} sectors, {5} page
    kAlgorithmRam,          // {0} start, {1} size, {2} where it comes from
    kRamFromProject,
    kRamFromDevice,
    kRamDefault,
    kRamTooSmall,           // {0} bytes needed
    kStoringAlgorithm,      // {0} host
    kPasswordPrompt,
    kPasswordWrong,
    kUploadCancelled,
    kUploadFailed,          // {0} error
    kNoFlmPartition,
    kFlmRecordTooLarge,     // {0} bytes, {1} limit
    kUploadNoChip,
    kReplaceBuiltinDriver,  // {0} driver
    kFlmSlotsFull,          // {0} count
    kAlgorithmUploaded,     // {0} id, {1} name
    kAlgorithmAlreadyStored,  // {0} id, {1} name
    kAlgorithmBound,
    kChipMovedFrom,          // {0} names
    kUploadedNotBound,       // {0} id, {1} name, {2} error
    kOtherAlgorithmActive,   // {0} id
    kReconnectForLayout,

    // .FLM problems
    kFlmNotElf,
    kFlmNotArm,
    kFlmDamaged,
    kFlmNotAlgorithm,     // {0} what is missing
    kFlmMissingFunction,  // {0} function
    kFlmTooLarge,
    kFlmBadFlashDevice,

    // Driver messages (message boxes, Build Output, progress bar)
    kConnectionLost,  // {0} error
    kConditionalBreakpoints,
    kConditionalBreakpointsLine,
    kNoFreeBreakpoint,   // {0} address, {1} count
    kBadWatchpoint,      // {0} address, {1} size, {2} count
    kRemoveBreakpointFailed,  // {0} address, {1} error
    kNoFlashOperation,
    kProgressProgramming,
    kProgressVerify,
    kFlashDownloadFailed,  // {0} error
    kProgrammingDone,      // {0} bytes, {1} seconds
    kFlashEraseFailed,     // {0} error
    kFullEraseDone,
    kVerifyFailed,    // {0} error
    kVerifyMismatch,  // {0} address
    kVerifyOk,
    kApplicationRunning,
    kResetFailedWarning,  // {0} error
    kResetFailed,         // {0} error
    kFlashLoadFinished,   // {0} time
    kAddressNotSet,
    kCannotConnectDebugger,  // {0} host:port, {1} error
    kConnectedTo,            // {0} host:port, {1} core, {2} breakpoints, {3} watchpoints
    kUnknownCore,
    kCoreWithFpu,  // {0} core
    kMemoryNotReadable,
    kNoFlashDriverWarning,
    kFlashDiffersWarning,  // {0} address
    kRttStarted,        // {0} host:port
    kRttCannotConnect,  // {0} error
    kRttClosed,

    // Error details (debug session, network)
    kErrNoAnswer,  // {0} host
    kErrNoTarget,
    kErrNoReply,  // {0} packet
    kErrConnectionLost,
    kErrBadRegisterReply,
    kErrStepFailed,
    kErrCannotRun,  // {0} the server's reply
    kErrResetFailed,
    kErrNoFreeBreakpoint,
    kErrServerRefused,  // {0} the server's reply
    kErrTargetRunning,
    kErrNoFlashDriver,
    kErrNothingInFlash,
    kErrOutsideFlash,  // {0} first, {1} last address
    kErrEraseFailed,     // {0} address
    kErrProgramFailed,   // {0} address
    kErrFinishFailed,
    kErrReadBackFailed,  // {0} address
    kErrCannotResolve,   // {0} host
    kErrCannotConnect,   // {0} host:port
    kErrNoHttpAnswer,    // {0} host:port
    kErrHttpStatus,      // {0} status
    kErrBadHttpAnswer,

    kTextCount
};

// Languages in the order of the dialog's list; 0 is English, the default
size_t LanguageCount();
const char* LanguageCode(size_t language);     // "en", "zh", ...
const wchar_t* LanguageName(size_t language);  // As shown in the list, in the language itself
// The language with this code; English if there is none
size_t FindLanguage(const std::string& code);

// The text in the language (UTF-8), English where it has no translation
const char* Get(size_t language, Text text);
// Get with {0}, {1}, ... replaced by the arguments
std::string Format(size_t language, Text text, std::initializer_list<std::string> args);
// Whether the language has its own text for it (tests: nothing forgotten)
bool Translated(size_t language, Text text);

// The language of the driver's messages; texts without a language use it
size_t Current();
void SetCurrent(size_t language);
const char* Get(Text text);
std::string Format(Text text, std::initializer_list<std::string> args);

#ifdef _WIN32
// The user's choice, kept in the registry (HKCU\Software\GdbEsp32): English
// unless another language was chosen
size_t LoadSaved();
void Save(size_t language);
// Makes the saved language current, if µVision can show it: its message boxes
// and output windows take text in the system code page (ANSI). Otherwise the
// messages stay in English. (The settings dialog is Unicode, it shows any.)
void UseSaved();
// UTF-8 -> system code page, for µVision
std::string ToAnsi(const std::string& text);
#endif

} // namespace i18n

#endif // I18N_H
