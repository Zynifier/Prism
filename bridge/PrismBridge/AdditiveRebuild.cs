// Rebuilds an additive sequence that is additive against another sequence (ABPT_AnimScaled or
// ABPT_AnimFrame) into the full animation it was authored as, so the editor can recompute the
// additive itself.
//
// CUE4Parse's own rebuild (AnimConverter.ConvertAdditive) gets two things wrong for these:
//   - AnimScaled picks base frame `frame % baseFrames`; the engine stretches the base sequence over
//     the additive's length (UAnimSequence::GetAdditiveBasePose: base time = time * base length /
//     length);
//   - the AnimScaled base pose gives bones without a track an identity transform with zero scale
//     instead of their reference pose, which collapses those bones.
// So the deltas are recovered from CUE4Parse's rebuild on the reference pose (which is correct),
// and applied again on the right base frames here.
using CUE4Parse.UE4.Assets.Exports.Animation;
using CUE4Parse.UE4.Objects.Core.Math;
using CUE4Parse_Conversion.Animations;
using CUE4Parse_Conversion.Writers.ActorX.Structs.Animations;

namespace PrismBridge;

internal static class AdditiveRebuild
{
    /// <summary>Whether <see cref="Rebuild"/> handles this sequence (CUE4Parse handles the rest).</summary>
    public static bool Applies(UAnimSequence sequence) =>
        sequence.IsValidAdditive() && sequence.RefPoseType is EAdditiveBasePoseType.ABPT_AnimScaled or EAdditiveBasePoseType.ABPT_AnimFrame;

    /// <summary>
    /// The full local-space pose of every frame, [frame][bone] over the sequence skeleton's bones,
    /// and the converted set (for its skeleton and frame count).
    /// </summary>
    public static FTransform[][] Rebuild(UAnimSequence sequence, out CAnimSet set)
    {
        // Deltas on the reference pose: CUE4Parse rebuilds those correctly.
        var type = sequence.RefPoseType;
        sequence.RefPoseType = EAdditiveBasePoseType.ABPT_RefPose;
        try { set = AnimConverter.ConvertAnims(sequence); }
        finally { sequence.RefPoseType = type; }
        var seq = set.Sequences.FirstOrDefault() ?? throw new InvalidDataException($"{sequence.Name} has no decodable tracks.");

        var refSkeleton = set.Skeleton.ReferenceSkeleton;
        var rest = refSkeleton.FinalRefBonePose;
        var parents = refSkeleton.FinalRefBoneInfo.Select(b => b.ParentIndex).ToArray();
        var bones = Math.Min(rest.Length, parents.Length);
        var frames = Math.Max(1, seq.NumFrames);
        var meshSpace = sequence.AdditiveAnimType == EAdditiveAnimationType.AAT_RotationOffsetMeshSpace;

        var restPose = new FTransform[bones];
        for (var b = 0; b < bones; b++) restPose[b] = Copy(rest[b]);
        if (meshSpace) ToMeshRotation(restPose, parents);

        // The base sequence, full poses.
        var baseSequence = sequence.RefPoseSeq?.Load<UAnimSequence>() ?? throw new InvalidDataException("base sequence did not load");
        var baseSet = AnimConverter.ConvertAnims(baseSequence);
        var baseSeq = baseSet.Sequences.FirstOrDefault() ?? throw new InvalidDataException($"base {baseSequence.Name} has no decodable tracks");
        var baseFrames = Math.Max(1, baseSeq.NumFrames);

        var result = new FTransform[frames][];
        for (var f = 0; f < frames; f++)
        {
            // This frame as the reference-pose rebuild has it, then the delta it carries.
            var full = Sample(seq, f, frames, bones, rest);
            if (meshSpace) ToMeshRotation(full, parents);

            var at = type == EAdditiveBasePoseType.ABPT_AnimFrame
                ? Math.Clamp(sequence.RefFrameIndex, 0, baseFrames - 1)
                : frames > 1 ? f * (baseFrames - 1) / (double)(frames - 1) : 0.0;
            var basePose = SampleAt(baseSeq, at, baseFrames, bones, rest);
            if (meshSpace) ToMeshRotation(basePose, parents);

            var pose = new FTransform[bones];
            for (var b = 0; b < bones; b++)
            {
                var r = restPose[b];
                var x = full[b];
                var deltaRot = x.Rotation * r.Rotation.Inverse();
                var deltaPos = x.Translation - r.Translation;
                var deltaScale = new FVector(Ratio(x.Scale3D.X, r.Scale3D.X), Ratio(x.Scale3D.Y, r.Scale3D.Y), Ratio(x.Scale3D.Z, r.Scale3D.Z));
                var p = basePose[b];
                var rot = deltaRot * p.Rotation;
                rot.Normalize();
                pose[b] = new FTransform(rot, p.Translation + deltaPos,
                    new FVector(p.Scale3D.X * (1 + deltaScale.X), p.Scale3D.Y * (1 + deltaScale.Y), p.Scale3D.Z * (1 + deltaScale.Z)));
            }
            if (meshSpace) ToLocalRotation(pose, parents);
            result[f] = pose;
        }
        return result;
    }

    private static float Ratio(float value, float rest) => MathF.Abs(rest) < 1e-8f ? 0f : value / rest - 1f;

    private static FTransform Copy(FTransform t) => new(t.Rotation, t.Translation, t.Scale3D);

    /// <summary>One key frame: tracks with keys, else the reference pose (retargeted like CUE4Parse does).</summary>
    private static FTransform[] Sample(CAnimSequence seq, int frame, int frames, int bones, FTransform[] rest)
    {
        var pose = new FTransform[bones];
        for (var b = 0; b < bones; b++)
        {
            var q = rest[b].Rotation;
            var p = rest[b].Translation;
            var s = rest[b].Scale3D;
            if (b < seq.Tracks.Count && seq.Tracks[b] is { } track && track.HasKeys())
            {
                track.GetBoneTransform(frame, frames, ref q, ref p, ref s);
                seq.RetargetBoneTransform(b, in rest[b], ref q, ref p, ref s);
            }
            pose[b] = new FTransform(q, p, s);
        }
        return pose;
    }

    /// <summary>A pose between key frames: linear in translation and scale, spherical in rotation.</summary>
    private static FTransform[] SampleAt(CAnimSequence seq, double at, int frames, int bones, FTransform[] rest)
    {
        var f0 = (int)Math.Floor(at);
        var f1 = Math.Min(f0 + 1, frames - 1);
        var alpha = (float)(at - f0);
        var a = Sample(seq, f0, frames, bones, rest);
        if (alpha < 1e-6f || f1 == f0) return a;
        var c = Sample(seq, f1, frames, bones, rest);
        for (var b = 0; b < bones; b++)
        {
            var rot = FQuat.Slerp(a[b].Rotation, c[b].Rotation, alpha);
            rot.Normalize();
            a[b] = new FTransform(rot,
                a[b].Translation + (c[b].Translation - a[b].Translation) * alpha,
                a[b].Scale3D + (c[b].Scale3D - a[b].Scale3D) * alpha);
        }
        return a;
    }

    private static void ToMeshRotation(FTransform[] pose, int[] parents)
    {
        for (var b = 1; b < pose.Length; b++)
            if (parents[b] >= 0 && parents[b] < b) pose[b].Rotation = pose[parents[b]].Rotation * pose[b].Rotation;
    }

    private static void ToLocalRotation(FTransform[] pose, int[] parents)
    {
        for (var b = pose.Length - 1; b > 0; b--)
            if (parents[b] >= 0 && parents[b] < b) pose[b].Rotation = pose[parents[b]].Rotation.Inverse() * pose[b].Rotation;
    }
}
