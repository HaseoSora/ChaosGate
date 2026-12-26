namespace ChaosGate;

// Ed25519 public keys (base64) whose signatures mark a plugin as official. Written by ChaosGate.Sign keygen.
internal static class OfficialKeys
{
    public static readonly string[] Ed25519 =
    {
        "M1ZWTvuVoHdQQdXvSSRC7vNTk+tTy4IbE/9I1iJHiHA=",
    };

    // The key GitHub holds. Good only for the updates list; SignedLists.UpdateRefusal says what that list may do.
    public static readonly string[] Updates =
    {
        "jzf/r7FdO2yhcd8EJ+uB6+5jKMUV88+cySBDRVmNedY=",
    };

    public static string[] For(string? track) => track == SignedLists.Updates ? Updates : Ed25519;
}
