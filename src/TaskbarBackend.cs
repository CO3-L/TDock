using System;

namespace TDock {
    internal enum EffectState {
        Off, On, Waiting, Unsupported, Error
    }

    internal enum CenterState {
        Off, Waiting, Centered, NoSpace, Unavailable
    }

    internal sealed class EffectResult {
        internal readonly EffectState State;
        internal readonly string Message;
        internal readonly CenterState Center;
        internal readonly bool AnimationFailed;
        internal readonly bool SymbolWaiting;

        internal EffectResult(EffectState state, string message, CenterState center = CenterState.Off,
                              bool animationFailed = false, bool symbolWaiting = false) {
            State = state;
            Message = message;
            Center = center;
            AnimationFailed = animationFailed;
            SymbolWaiting = symbolWaiting;
        }
    }

    internal static class EffectLimits {
        internal const int MinimumDuration = 300;
        internal const int MaximumDuration = 1200;
        internal const int DurationStep = 10;
        internal const int DefaultDuration = 720;

        internal static bool ValidDuration(int duration) {
            return duration >= MinimumDuration && duration <= MaximumDuration && duration % DurationStep == 0;
        }
    }

    internal interface ITaskbarBackend : IDisposable {
        bool SupportsCenter { get; }
        string UnsupportedWindowsMessage { get; }
        bool IsSupportedWindows();
        EffectResult Sync(bool animate, bool center, int duration);
    }
}
