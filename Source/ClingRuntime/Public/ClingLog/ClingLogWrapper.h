#pragma once

#include "CoreMinimal.h"
#include "ClingLog.h"
#include "Logging/LogMacros.h"

/**
 * UE_LOG wrapper for Cling interpreter environment.
 * 
 * Problem: UE_LOG macro expands to code with static variables in a scope.
 * In function scope, each call has independent static variables.
 * But in Cling's global execution context, static variables are shared globally,
 * causing all UE_LOG calls to output the same content.
 * 
 * Solution: Wrap the UE_LOG call in a lambda to create an independent function scope.
 */

// ============================================================================
// Method 1: Lambda wrapper macro (maintains full UE_LOG functionality)
// ============================================================================

/**
 * CLING_LOG - Direct replacement for UE_LOG in Cling environment
 * Usage: CLING_LOG(LogCling, Log, TEXT("Hello %s"), TEXT("World"));
 */
#define CLING_LOG(CategoryName, Verbosity, Format, ...) \
    [&]() { UE_LOG(CategoryName, Verbosity, Format, ##__VA_ARGS__); }()

/**
 * Shorthand macros for common log categories and verbosities
 */
#define CLING_LOG_DISPLAY(Format, ...)  CLING_LOG(LogCling, Display, Format, ##__VA_ARGS__)
#define CLING_LOG_LOG(Format, ...)      CLING_LOG(LogCling, Log, Format, ##__VA_ARGS__)
#define CLING_LOG_WARNING(Format, ...)  CLING_LOG(LogCling, Warning, Format, ##__VA_ARGS__)
#define CLING_LOG_ERROR(Format, ...)    CLING_LOG(LogCling, Error, Format, ##__VA_ARGS__)
#define CLING_LOG_VERBOSE(Format, ...)  CLING_LOG(LogCling, Verbose, Format, ##__VA_ARGS__)

// ============================================================================
// Method 2: Template functions (bypasses UE_LOG macro entirely)
// ============================================================================

namespace ClingLog
{
    /**
     * Direct logging function that bypasses UE_LOG macro.
     * No static variables involved, safe for Cling global context.
     * 
     * @param Verbosity - Log verbosity level
     * @param Format - Printf-style format string
     * @param Args - Format arguments
     */
    template<typename... Args>
    FORCEINLINE void Log(ELogVerbosity::Type Verbosity, const TCHAR* Format, Args... InArgs)
    {
        FMsg::Logf_Internal(TEXT(__FILE__), __LINE__, LogCling.GetCategoryName(), Verbosity, Format, InArgs...);
    }

    /**
     * Log with custom category
     */
    template<typename... Args>
    FORCEINLINE void LogCategory(const FLogCategoryBase& Category, ELogVerbosity::Type Verbosity, const TCHAR* Format, Args... InArgs)
    {
        FMsg::Logf_Internal(TEXT(__FILE__), __LINE__, Category.GetCategoryName(), Verbosity, Format, InArgs...);
    }

    // Convenience functions with preset verbosity
    template<typename... Args>
    FORCEINLINE void Display(const TCHAR* Format, Args... InArgs)
    {
        Log(ELogVerbosity::Display, Format, InArgs...);
    }

    template<typename... Args>
    FORCEINLINE void Info(const TCHAR* Format, Args... InArgs)
    {
        Log(ELogVerbosity::Log, Format, InArgs...);
    }

    template<typename... Args>
    FORCEINLINE void Warning(const TCHAR* Format, Args... InArgs)
    {
        Log(ELogVerbosity::Warning, Format, InArgs...);
    }

    template<typename... Args>
    FORCEINLINE void Error(const TCHAR* Format, Args... InArgs)
    {
        Log(ELogVerbosity::Error, Format, InArgs...);
    }

    template<typename... Args>
    FORCEINLINE void Verbose(const TCHAR* Format, Args... InArgs)
    {
        Log(ELogVerbosity::Verbose, Format, InArgs...);
    }

    template<typename... Args>
    FORCEINLINE void VeryVerbose(const TCHAR* Format, Args... InArgs)
    {
        Log(ELogVerbosity::VeryVerbose, Format, InArgs...);
    }

    // ========================================================================
    // FString overloads for convenience (auto-converts to TCHAR*)
    // ========================================================================
    
    FORCEINLINE void Display(const FString& Message)
    {
        Log(ELogVerbosity::Display, TEXT("%s"), *Message);
    }

    FORCEINLINE void Info(const FString& Message)
    {
        Log(ELogVerbosity::Log, TEXT("%s"), *Message);
    }

    FORCEINLINE void Warning(const FString& Message)
    {
        Log(ELogVerbosity::Warning, TEXT("%s"), *Message);
    }

    FORCEINLINE void Error(const FString& Message)
    {
        Log(ELogVerbosity::Error, TEXT("%s"), *Message);
    }

    // ========================================================================
    // Print to screen (GEngine->AddOnScreenDebugMessage)
    // ========================================================================

    /**
     * Print message to screen (useful for visual debugging in Cling)
     * @param Key - Message key (-1 for auto-increment)
     * @param Duration - How long to display (seconds)
     * @param Color - Text color
     * @param Message - Message to display
     */
    FORCEINLINE void Screen(int32 Key, float Duration, FColor Color, const FString& Message)
    {
        if (GEngine)
        {
            GEngine->AddOnScreenDebugMessage(Key, Duration, Color, Message);
        }
    }

    FORCEINLINE void Screen(const FString& Message, float Duration = 5.0f)
    {
        Screen(-1, Duration, FColor::Green, Message);
    }

    template<typename... Args>
    FORCEINLINE void Screen(float Duration, FColor Color, const TCHAR* Format, Args... InArgs)
    {
        if (GEngine)
        {
            GEngine->AddOnScreenDebugMessage(-1, Duration, Color, FString::Printf(Format, InArgs...));
        }
    }
}

// ============================================================================
// Method 3: Simple print macro (most concise for quick debugging)
// ============================================================================

/**
 * CPRINT - Quick print macro for Cling debugging
 * Outputs to both log and screen
 */
#define CPRINT(Format, ...) \
    do { \
        FString _ClingMsg = FString::Printf(Format, ##__VA_ARGS__); \
        ClingLog::Info(TEXT("%s"), *_ClingMsg); \
        ClingLog::Screen(_ClingMsg); \
    } while(0)

/**
 * CLOG - Simplified log macro (just message, no category/verbosity needed)
 */
#define CLOG(Format, ...) ClingLog::Info(Format, ##__VA_ARGS__)
