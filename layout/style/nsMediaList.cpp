/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * representation of media lists used when linking to style sheets or by
 * @media rules
 */

#include "nsMediaList.h"

#include "mozAutoDocUpdate.h"
#include "mozilla/dom/MediaListBinding.h"
#include "mozilla/StyleSheet.h"
#include "nsCSSParser.h"
#include "nsCSSRules.h"
#include <algorithm>

using namespace mozilla::dom;

template <class Numeric>
int32_t DoCompare(Numeric a, Numeric b)
{
  if (a == b)
    return 0;
  if (a < b)
    return -1;
  return 1;
}

static bool
IsRatioComponent(const nsCSSValue& aValue)
{
  return aValue.GetUnit() == eCSSUnit_Number ||
         aValue.GetUnit() == eCSSUnit_Integer;
}

static bool
IsRatioValue(const nsCSSValue& aValue)
{
  return aValue.GetUnit() == eCSSUnit_Array &&
         aValue.GetArrayValue()->Count() == 2 &&
         IsRatioComponent(aValue.GetArrayValue()->Item(0)) &&
         IsRatioComponent(aValue.GetArrayValue()->Item(1));
}

static double
RatioComponentValue(const nsCSSValue& aValue, uint32_t aIndex)
{
  const nsCSSValue& v = aValue.GetArrayValue()->Item(aIndex);
  return v.GetUnit() == eCSSUnit_Integer ? double(v.GetIntValue())
                                         : double(v.GetFloatValue());
}

struct MediaQueryTypedCalcLengthResult
{
  double mValue;
  int32_t mExponent;
};

static bool
EvaluateMediaQueryTypedCalcLength(nsPresContext* aPresContext,
                                  const nsCSSValue& aValue,
                                  MediaQueryTypedCalcLengthResult& aResult)
{
  switch (aValue.GetUnit()) {
    case eCSSUnit_Calc: {
      nsCSSValue::Array* array = aValue.GetArrayValue();
      MOZ_ASSERT(array->Count() == 1, "unexpected length");
      return EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(0),
                                               aResult);
    }

    case eCSSUnit_Calc_Plus:
    case eCSSUnit_Calc_Minus: {
      nsCSSValue::Array* array = aValue.GetArrayValue();
      MOZ_ASSERT(array->Count() == 2, "unexpected length");
      MediaQueryTypedCalcLengthResult lhs;
      MediaQueryTypedCalcLengthResult rhs;
      if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(0), lhs) ||
          !EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(1), rhs) ||
          lhs.mExponent != rhs.mExponent) {
        return false;
      }
      aResult.mExponent = lhs.mExponent;
      aResult.mValue = aValue.GetUnit() == eCSSUnit_Calc_Plus
                         ? lhs.mValue + rhs.mValue
                         : lhs.mValue - rhs.mValue;
      return true;
    }

    case eCSSUnit_Calc_Times_L:
    case eCSSUnit_Calc_Times_R:
    case eCSSUnit_Calc_Divided: {
      nsCSSValue::Array* array = aValue.GetArrayValue();
      MOZ_ASSERT(array->Count() == 2, "unexpected length");
      MediaQueryTypedCalcLengthResult lhs;
      MediaQueryTypedCalcLengthResult rhs;
      if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(0), lhs) ||
          !EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(1), rhs)) {
        return false;
      }
      if (aValue.GetUnit() == eCSSUnit_Calc_Divided) {
        if (rhs.mValue == 0.0) {
          return false;
        }
        aResult.mValue = lhs.mValue / rhs.mValue;
        aResult.mExponent = lhs.mExponent - rhs.mExponent;
      } else {
        aResult.mValue = lhs.mValue * rhs.mValue;
        aResult.mExponent = lhs.mExponent + rhs.mExponent;
      }
      return true;
    }

    case eCSSUnit_Calc_Min:
    case eCSSUnit_Calc_Max:
    case eCSSUnit_Calc_Clamp:
    case eCSSUnit_Calc_Abs:
    case eCSSUnit_Calc_Sign:
    case eCSSUnit_Calc_Round_Nearest:
    case eCSSUnit_Calc_Round_Up:
    case eCSSUnit_Calc_Round_Down:
    case eCSSUnit_Calc_Round_ToZero:
    case eCSSUnit_Calc_Mod:
    case eCSSUnit_Calc_Rem:
    case eCSSUnit_Calc_Hypot: {
      nsCSSValue::Array* array = aValue.GetArrayValue();
      MOZ_ASSERT(array->Count() >= 1, "unexpected length");

      MediaQueryTypedCalcLengthResult result;
      if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(0),
                                             result)) {
        return false;
      }

      if (aValue.GetUnit() == eCSSUnit_Calc_Clamp) {
        MediaQueryTypedCalcLengthResult center;
        MediaQueryTypedCalcLengthResult max;
        if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(1),
                                               center) ||
            !EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(2),
                                               max) ||
            result.mExponent != center.mExponent ||
            result.mExponent != max.mExponent) {
          return false;
        }
        aResult.mExponent = result.mExponent;
        aResult.mValue = std::max(result.mValue,
                                  std::min(center.mValue, max.mValue));
        return true;
      }

      if (aValue.GetUnit() == eCSSUnit_Calc_Abs) {
        aResult.mExponent = result.mExponent;
        aResult.mValue = std::abs(result.mValue);
        return true;
      }

      if (aValue.GetUnit() == eCSSUnit_Calc_Sign) {
        aResult.mExponent = 0;
        aResult.mValue = result.mValue > 0.0 ? 1.0 : (result.mValue < 0.0 ? -1.0 : 0.0);
        return true;
      }

      if (aValue.GetUnit() == eCSSUnit_Calc_Round_Nearest ||
          aValue.GetUnit() == eCSSUnit_Calc_Round_Up ||
          aValue.GetUnit() == eCSSUnit_Calc_Round_Down ||
          aValue.GetUnit() == eCSSUnit_Calc_Round_ToZero ||
          aValue.GetUnit() == eCSSUnit_Calc_Mod ||
          aValue.GetUnit() == eCSSUnit_Calc_Rem) {
        MediaQueryTypedCalcLengthResult rhs;
        if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(1),
                                               rhs) ||
            result.mExponent != rhs.mExponent) {
          return false;
        }
        aResult.mExponent = result.mExponent;
        if (rhs.mValue == 0.0) {
          aResult.mValue = std::numeric_limits<double>::quiet_NaN();
        } else if (aValue.GetUnit() == eCSSUnit_Calc_Mod) {
          aResult.mValue = result.mValue - std::floor(result.mValue / rhs.mValue) * rhs.mValue;
        } else if (aValue.GetUnit() == eCSSUnit_Calc_Rem) {
          aResult.mValue = std::fmod(result.mValue, rhs.mValue);
        } else {
          double step = std::abs(rhs.mValue);
          double q = result.mValue / step;
          if (aValue.GetUnit() == eCSSUnit_Calc_Round_Up) {
            aResult.mValue = std::ceil(q) * step;
          } else if (aValue.GetUnit() == eCSSUnit_Calc_Round_Down) {
            aResult.mValue = std::floor(q) * step;
          } else if (aValue.GetUnit() == eCSSUnit_Calc_Round_ToZero) {
            aResult.mValue = std::trunc(q) * step;
          } else {
            aResult.mValue = std::floor(q + 0.5) * step;
          }
        }
        return true;
      }

      if (aValue.GetUnit() == eCSSUnit_Calc_Hypot) {
        double sumSq = result.mValue * result.mValue;
        for (uint32_t i = 1; i < array->Count(); ++i) {
          MediaQueryTypedCalcLengthResult item;
          if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(i),
                                                 item) ||
              item.mExponent != result.mExponent) {
            return false;
          }
          sumSq += item.mValue * item.mValue;
        }
        aResult.mExponent = result.mExponent;
        aResult.mValue = std::sqrt(sumSq);
        return true;
      }

      for (uint32_t i = 1; i < array->Count(); ++i) {
        MediaQueryTypedCalcLengthResult item;
        if (!EvaluateMediaQueryTypedCalcLength(aPresContext, array->Item(i),
                                               item) ||
            result.mExponent != item.mExponent) {
          return false;
        }
        result.mValue = aValue.GetUnit() == eCSSUnit_Calc_Min
                          ? std::min(result.mValue, item.mValue)
                          : std::max(result.mValue, item.mValue);
      }
      aResult = result;
      return true;
    }

    case eCSSUnit_Number:
      aResult.mValue = aValue.GetFloatValue();
      aResult.mExponent = 0;
      return true;

    default:
      break;
  }

  if (!aValue.IsLengthUnit()) {
    return false;
  }

  aResult.mValue = double(nsRuleNode::CalcLengthWithInitialFont(aPresContext,
                                                                aValue));
  aResult.mExponent = 1;
  return true;
}

static bool
ComputeMediaQueryTypedCalcLength(nsPresContext* aPresContext,
                                 const nsCSSValue& aValue,
                                 nscoord& aResult)
{
  if (aValue.IsLengthUnit()) {
    aResult = nsRuleNode::CalcLengthWithInitialFont(aPresContext, aValue);
    return true;
  }

  MediaQueryTypedCalcLengthResult result;
  if (!EvaluateMediaQueryTypedCalcLength(aPresContext, aValue, result) ||
      result.mExponent != 1) {
    return false;
  }

  aResult = NSToCoordFloorClamped(result.mValue);
  return true;
}

bool
nsMediaExpression::Matches(nsPresContext *aPresContext,
                           const nsCSSValue& aActualValue) const
{
  const nsCSSValue& actual = aActualValue;
  const nsCSSValue& required = mValue;

  // If we don't have the feature, the match fails.
  if (actual.GetUnit() == eCSSUnit_Null) {
    return false;
  }

  // If the expression had no value to match, the match succeeds,
  // unless the value is an integer 0 or a zero length.
  if (required.GetUnit() == eCSSUnit_Null) {
    if (actual.GetUnit() == eCSSUnit_Integer)
      return actual.GetIntValue() != 0;
    if (actual.IsLengthUnit())
      return actual.GetFloatValue() != 0;
    return true;
  }

  NS_ASSERTION(mFeature->mRangeType == nsMediaFeature::eMinMaxAllowed ||
               mRange == nsMediaExpression::eEqual, "yikes");
  int32_t cmp; // -1 (actual < required)
               //  0 (actual == required)
               //  1 (actual > required)
  switch (mFeature->mValueType) {
    case nsMediaFeature::eLength:
      {
        NS_ASSERTION(actual.IsLengthUnit(), "bad actual value");
        NS_ASSERTION(required.IsLengthUnit() || required.IsCalcUnit(),
                     "bad required value");
        nscoord actualCoord = nsRuleNode::CalcLengthWithInitialFont(
                                aPresContext, actual);
        nscoord requiredCoord;
        if (!ComputeMediaQueryTypedCalcLength(aPresContext, required,
                                              requiredCoord)) {
          return false;
        }
        cmp = DoCompare(actualCoord, requiredCoord);
      }
      break;
    case nsMediaFeature::eInteger:
    case nsMediaFeature::eBoolInteger:
      {
        NS_ASSERTION(actual.GetUnit() == eCSSUnit_Integer,
                     "bad actual value");
        NS_ASSERTION(required.GetUnit() == eCSSUnit_Integer,
                     "bad required value");
        NS_ASSERTION(mFeature->mValueType != nsMediaFeature::eBoolInteger ||
                     actual.GetIntValue() == 0 || actual.GetIntValue() == 1,
                     "bad actual bool integer value");
        NS_ASSERTION(mFeature->mValueType != nsMediaFeature::eBoolInteger ||
                     required.GetIntValue() == 0 || required.GetIntValue() == 1,
                     "bad required bool integer value");
        cmp = DoCompare(actual.GetIntValue(), required.GetIntValue());
      }
      break;
    case nsMediaFeature::eFloat:
      {
        NS_ASSERTION(actual.GetUnit() == eCSSUnit_Number,
                     "bad actual value");
        NS_ASSERTION(required.GetUnit() == eCSSUnit_Number,
                     "bad required value");
        cmp = DoCompare(actual.GetFloatValue(), required.GetFloatValue());
      }
      break;
    case nsMediaFeature::eIntRatio:
    case nsMediaFeature::eFloatRatio:
      {
        NS_ASSERTION(IsRatioValue(actual), "bad actual value");
        NS_ASSERTION(IsRatioValue(required), "bad required value");
        // Convert to double so we can multiply without worry.  Note
        // that while the spec requires that both halves of |required|
        // be positive, the numerator or denominator of |actual| might
        // be zero (e.g., when testing 'aspect-ratio' on a 0-width or
        // 0-height iframe).
        cmp = DoCompare(RatioComponentValue(actual, 0) *
                        RatioComponentValue(required, 1),
                        RatioComponentValue(required, 0) *
                        RatioComponentValue(actual, 1));
      }
      break;
    case nsMediaFeature::eResolution:
      {
        NS_ASSERTION(actual.GetUnit() == eCSSUnit_Inch ||
                     actual.GetUnit() == eCSSUnit_Pixel ||
                     actual.GetUnit() == eCSSUnit_Centimeter,
                     "bad actual value");
        NS_ASSERTION(required.GetUnit() == eCSSUnit_Inch ||
                     required.GetUnit() == eCSSUnit_Pixel ||
                     required.GetUnit() == eCSSUnit_Centimeter,
                     "bad required value");
        float actualDPI = actual.GetFloatValue();
        float overrideDPPX = aPresContext->GetOverrideDPPX();

        if (overrideDPPX > 0) {
          actualDPI = overrideDPPX * 96.0f;
        } else if (actual.GetUnit() == eCSSUnit_Centimeter) {
          actualDPI = actualDPI * 2.54f;
        } else if (actual.GetUnit() == eCSSUnit_Pixel) {
          actualDPI = actualDPI * 96.0f;
        }
        float requiredDPI = required.GetFloatValue();
        if (required.GetUnit() == eCSSUnit_Centimeter) {
          requiredDPI = requiredDPI * 2.54f;
        } else if (required.GetUnit() == eCSSUnit_Pixel) {
          requiredDPI = requiredDPI * 96.0f;
        }
        cmp = DoCompare(actualDPI, requiredDPI);
      }
      break;
    case nsMediaFeature::eEnumerated:
      {
        NS_ASSERTION(actual.GetUnit() == eCSSUnit_Enumerated,
                     "bad actual value");
        NS_ASSERTION(required.GetUnit() == eCSSUnit_Enumerated,
                     "bad required value");
        NS_ASSERTION(mFeature->mRangeType == nsMediaFeature::eMinMaxNotAllowed,
                     "bad range"); // we asserted above about mRange
        // We don't really need DoCompare, but it doesn't hurt (and
        // maybe the compiler will condense this case with eInteger).
        cmp = DoCompare(actual.GetIntValue(), required.GetIntValue());
      }
      break;
    case nsMediaFeature::eIdent:
      {
        NS_ASSERTION(actual.GetUnit() == eCSSUnit_Ident,
                     "bad actual value");
        NS_ASSERTION(required.GetUnit() == eCSSUnit_Ident,
                     "bad required value");
        NS_ASSERTION(mFeature->mRangeType == nsMediaFeature::eMinMaxNotAllowed,
                     "bad range");
        cmp = !(actual == required); // string comparison
      }
      break;
  }
  switch (mRange) {
    case nsMediaExpression::eMin:
      return cmp != -1;
    case nsMediaExpression::eMax:
      return cmp != 1;
    case nsMediaExpression::eEqual:
      return cmp == 0;
    case nsMediaExpression::eMinExclusive:
      return cmp == 1;
    case nsMediaExpression::eMaxExclusive:
      return cmp == -1;
  }
  NS_NOTREACHED("unexpected mRange");
  return false;
}

void
nsMediaQueryResultCacheKey::AddExpression(const nsMediaExpression* aExpression,
                                          bool aExpressionMatches)
{
  const nsMediaFeature *feature = aExpression->mFeature;
  FeatureEntry *entry = nullptr;
  for (uint32_t i = 0; i < mFeatureCache.Length(); ++i) {
    if (mFeatureCache[i].mFeature == feature) {
      entry = &mFeatureCache[i];
      break;
    }
  }
  if (!entry) {
    entry = mFeatureCache.AppendElement();
    if (!entry) {
      return; /* out of memory */
    }
    entry->mFeature = feature;
  }

  ExpressionEntry eentry = { *aExpression, aExpressionMatches };
  entry->mExpressions.AppendElement(eentry);
}

bool
nsMediaQueryResultCacheKey::Matches(nsPresContext* aPresContext) const
{
  if (aPresContext->Medium() != mMedium) {
    return false;
  }

  for (uint32_t i = 0; i < mFeatureCache.Length(); ++i) {
    const FeatureEntry *entry = &mFeatureCache[i];
    nsCSSValue actual;

    entry->mFeature->mGetter(aPresContext, entry->mFeature, actual);

    for (uint32_t j = 0; j < entry->mExpressions.Length(); ++j) {
      const ExpressionEntry &eentry = entry->mExpressions[j];
      if (eentry.mExpression.Matches(aPresContext, actual) !=
          eentry.mExpressionMatches) {
        return false;
      }
    }
  }

  return true;
}

bool
nsDocumentRuleResultCacheKey::AddMatchingRule(css::DocumentRule* aRule)
{
  MOZ_ASSERT(!mFinalized);
  return mMatchingRules.AppendElement(aRule);
}

void
nsDocumentRuleResultCacheKey::Finalize()
{
  mMatchingRules.Sort();
#ifdef DEBUG
  mFinalized = true;
#endif
}

#ifdef DEBUG
static bool
ArrayIsSorted(const nsTArray<css::DocumentRule*>& aRules)
{
  for (size_t i = 1; i < aRules.Length(); i++) {
    if (aRules[i - 1] > aRules[i]) {
      return false;
    }
  }
  return true;
}
#endif

bool
nsDocumentRuleResultCacheKey::Matches(
                       nsPresContext* aPresContext,
                       const nsTArray<css::DocumentRule*>& aRules) const
{
  MOZ_ASSERT(mFinalized);
  MOZ_ASSERT(ArrayIsSorted(mMatchingRules));
  MOZ_ASSERT(ArrayIsSorted(aRules));

#ifdef DEBUG
  for (css::DocumentRule* rule : mMatchingRules) {
    MOZ_ASSERT(aRules.BinaryIndexOf(rule) != aRules.NoIndex,
               "aRules must contain all rules in mMatchingRules");
  }
#endif

  // First check that aPresContext matches all the rules listed in
  // mMatchingRules.
  for (css::DocumentRule* rule : mMatchingRules) {
    if (!rule->UseForPresentation(aPresContext)) {
      return false;
    }
  }

  // Then check that all the rules in aRules that aren't also in
  // mMatchingRules do not match.

  // pointer to matching rules
  auto pm     = mMatchingRules.begin();
  auto pm_end = mMatchingRules.end();

  // pointer to all rules
  auto pr     = aRules.begin();
  auto pr_end = aRules.end();

  // mMatchingRules and aRules are both sorted by their pointer values,
  // so we can iterate over the two lists simultaneously.
  while (pr < pr_end) {
    while (pm < pm_end && *pm < *pr) {
      ++pm;
    }
    if (pm >= pm_end || *pm != *pr) {
      if ((*pr)->UseForPresentation(aPresContext)) {
        return false;
      }
    }
    ++pr;
  }
  return true;
}

#ifdef DEBUG
void
nsDocumentRuleResultCacheKey::List(FILE* aOut, int32_t aIndent) const
{
  for (css::DocumentRule* rule : mMatchingRules) {
    nsCString str;

    for (int32_t i = 0; i < aIndent; i++) {
      str.AppendLiteral("  ");
    }
    str.AppendLiteral("{ ");

    nsString condition;
    rule->GetConditionText(condition);
    AppendUTF16toUTF8(condition, str);

    str.AppendLiteral(" }\n");
    fprintf_stderr(aOut, "%s", str.get());
  }
}
#endif

size_t
nsDocumentRuleResultCacheKey::SizeOfExcludingThis(MallocSizeOf aMallocSizeOf) const
{
  size_t n = 0;
  n += mMatchingRules.ShallowSizeOfExcludingThis(aMallocSizeOf);
  return n;
}

void
AppendMediaExpressionToString(nsAString& aString,
                              const nsMediaExpression& aExpression)
{
  const nsMediaFeature* feature = aExpression.mFeature;
  if (feature->mReqFlags & nsMediaFeature::eHasWebkitPrefix) {
    aString.AppendLiteral("-webkit-");
  }
  if (aExpression.mRange == nsMediaExpression::eMin) {
    aString.AppendLiteral("min-");
  } else if (aExpression.mRange == nsMediaExpression::eMax) {
    aString.AppendLiteral("max-");
  }

  aString.Append(nsDependentAtomString(*feature->mName));

  if (aExpression.mValue.GetUnit() != eCSSUnit_Null) {
    if (aExpression.mRange == nsMediaExpression::eMinExclusive) {
      aString.AppendLiteral(" > ");
    } else if (aExpression.mRange == nsMediaExpression::eMaxExclusive) {
      aString.AppendLiteral(" < ");
    } else {
      aString.AppendLiteral(": ");
    }
    switch (feature->mValueType) {
      case nsMediaFeature::eLength:
        NS_ASSERTION(aExpression.mValue.IsLengthUnit() ||
                     aExpression.mValue.IsCalcUnit(), "bad unit");
        // Use 'width' as a property that takes length values
        // written in the normal way.
        aExpression.mValue.AppendToString(eCSSProperty_width, aString,
                                          nsCSSValue::eNormalized);
        break;
      case nsMediaFeature::eInteger:
      case nsMediaFeature::eBoolInteger:
        NS_ASSERTION(aExpression.mValue.GetUnit() == eCSSUnit_Integer,
                     "bad unit");
        // Use 'z-index' as a property that takes integer values
        // written without anything extra.
        aExpression.mValue.AppendToString(eCSSProperty_z_index, aString,
                                          nsCSSValue::eNormalized);
        break;
      case nsMediaFeature::eFloat:
        {
          NS_ASSERTION(aExpression.mValue.GetUnit() == eCSSUnit_Number,
                       "bad unit");
          // Use 'line-height' as a property that takes float values
          // written in the normal way.
          aExpression.mValue.AppendToString(eCSSProperty_line_height, aString,
                                            nsCSSValue::eNormalized);
        }
        break;
      case nsMediaFeature::eIntRatio:
      case nsMediaFeature::eFloatRatio:
        {
          NS_ASSERTION(IsRatioValue(aExpression.mValue), "bad unit");
          nsCSSValue::Array* array = aExpression.mValue.GetArrayValue();
          NS_ASSERTION(array->Count() == 2, "unexpected length");
          array->Item(0).AppendToString(eCSSProperty_z_index, aString,
                                        nsCSSValue::eNormalized);
          if (RatioComponentValue(aExpression.mValue, 1) != 1.0) {
            aString.Append('/');
            array->Item(1).AppendToString(eCSSProperty_z_index, aString,
                                          nsCSSValue::eNormalized);
          }
        }
        break;
      case nsMediaFeature::eResolution:
        {
          aString.AppendFloat(aExpression.mValue.GetFloatValue());
          if (aExpression.mValue.GetUnit() == eCSSUnit_Inch) {
            aString.AppendLiteral("dpi");
          } else if (aExpression.mValue.GetUnit() == eCSSUnit_Pixel) {
            aString.AppendLiteral("dppx");
          } else {
            NS_ASSERTION(aExpression.mValue.GetUnit() == eCSSUnit_Centimeter,
                         "bad unit");
            aString.AppendLiteral("dpcm");
          }
        }
        break;
      case nsMediaFeature::eEnumerated:
        NS_ASSERTION(aExpression.mValue.GetUnit() == eCSSUnit_Enumerated,
                     "bad unit");
        AppendASCIItoUTF16(
            nsCSSProps::ValueToKeyword(aExpression.mValue.GetIntValue(),
                                       feature->mData.mKeywordTable),
            aString);
        break;
      case nsMediaFeature::eIdent:
        NS_ASSERTION(aExpression.mValue.GetUnit() == eCSSUnit_Ident,
                     "bad unit");
        aString.Append(aExpression.mValue.GetStringBufferValue());
        break;
    }
  }
}

namespace {

// Media features are answered by the presentation itself and never come back
// unknown; ConditionEval::Unknown only appears for style(), which @media does
// not define, and resolves to no match.  Only leaves actually visited reach the
// cache key, which keeps the key honest when the tree short-circuits.
class MediaConditionEvaluator final : public nsConditionEvaluator
{
public:
  MediaConditionEvaluator(nsPresContext* aPresContext,
                          nsMediaQueryResultCacheKey* aKey)
    : mPresContext(aPresContext), mKey(aKey) {}

  ConditionEval EvaluateFeature(const nsMediaExpression& aExpression) override
  {
    nsCSSValue actual;
      (aExpression.mFeature->mGetter)(mPresContext, aExpression.mFeature,
                                      actual);
    const bool matches = aExpression.Matches(mPresContext, actual);
    if (mKey) {
      mKey->AddExpression(&aExpression, matches);
    }
    return matches ? ConditionEval::True : ConditionEval::False;
  }

  ConditionEval EvaluateStyle(const nsConditionTree&) override
  {
    return ConditionEval::Unknown;
  }

private:
  nsPresContext* mPresContext;
  nsMediaQueryResultCacheKey* mKey;
};

} // anonymous namespace

void
nsMediaQuery::AppendToString(nsAString& aString) const
{
  if (mHadUnknownExpression) {
    aString.AppendLiteral("not all");
    return;
  }

  NS_ASSERTION(!mNegated || !mHasOnly, "can't have not and only");
  NS_ASSERTION(!mTypeOmitted || (!mNegated && !mHasOnly),
               "can't have not or only when type is omitted");
  if (!mTypeOmitted) {
    if (mNegated) {
      aString.AppendLiteral("not ");
    } else if (mHasOnly) {
      aString.AppendLiteral("only ");
    }
    aString.Append(nsDependentAtomString(mMediaType));
  }

  if (mCondition) {
    if (!mTypeOmitted) {
      aString.AppendLiteral(" and ");
    }
    mCondition->AppendToString(aString);
  }
}

nsMediaQuery*
nsMediaQuery::Clone() const
{
  return new nsMediaQuery(*this);
}

bool
nsMediaQuery::Matches(nsPresContext* aPresContext,
                      nsMediaQueryResultCacheKey* aKey) const
{
  if (mHadUnknownExpression)
    return false;

  // The query as a whole is the media type test conjoined with the condition
  // tree, so evaluate it in three-valued logic: an unknown condition must not
  // be flattened to false before mNegated is applied, or "not unknown" would
  // come out true instead of unknown.
  ConditionEval eval =
    (mMediaType == aPresContext->Medium() || mMediaType == nsGkAtoms::all)
      ? ConditionEval::True : ConditionEval::False;

  if (eval == ConditionEval::True && mCondition) {
    MediaConditionEvaluator evaluator(aPresContext, aKey);
    eval = mCondition->Matches(evaluator);
  }

  if (mNegated) {
    eval = NegateConditionEval(eval);
  }

  return eval == ConditionEval::True;
}

NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(nsMediaList)
  NS_WRAPPERCACHE_INTERFACE_MAP_ENTRY
  NS_INTERFACE_MAP_ENTRY(nsIDOMMediaList)
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

NS_IMPL_CYCLE_COLLECTING_ADDREF(nsMediaList)
NS_IMPL_CYCLE_COLLECTING_RELEASE(nsMediaList)

NS_IMPL_CYCLE_COLLECTION_WRAPPERCACHE_0(nsMediaList)

nsMediaList::nsMediaList()
  : mStyleSheet(nullptr)
{
}

nsMediaList::~nsMediaList()
{
}

/* virtual */ JSObject*
nsMediaList::WrapObject(JSContext* aCx, JS::Handle<JSObject*> aGivenProto)
{
  return MediaListBinding::Wrap(aCx, this, aGivenProto);
}

void
nsMediaList::GetText(nsAString& aMediaText)
{
  aMediaText.Truncate();

  for (int32_t i = 0, i_end = mArray.Length(); i < i_end; ++i) {
    nsMediaQuery* query = mArray[i];

    query->AppendToString(aMediaText);

    if (i + 1 < i_end) {
      aMediaText.AppendLiteral(", ");
    }
  }
}

// XXXbz this is so ill-defined in the spec, it's not clear quite what
// it should be doing....
void
nsMediaList::SetText(const nsAString& aMediaText)
{
  nsCSSParser parser;
  parser.ParseMediaList(aMediaText, nullptr, 0, this);
}

bool
nsMediaList::Matches(nsPresContext* aPresContext,
                     nsMediaQueryResultCacheKey* aKey)
{
  for (int32_t i = 0, i_end = mArray.Length(); i < i_end; ++i) {
    if (mArray[i]->Matches(aPresContext, aKey)) {
      return true;
    }
  }
  return mArray.IsEmpty();
}

void
nsMediaList::SetStyleSheet(StyleSheet* aSheet)
{
  NS_ASSERTION(aSheet == mStyleSheet || !aSheet || !mStyleSheet,
               "multiple style sheets competing for one media list");
  mStyleSheet = aSheet;
}

already_AddRefed<nsMediaList>
nsMediaList::Clone()
{
  RefPtr<nsMediaList> result = new nsMediaList();
  result->mArray.AppendElements(mArray.Length());
  for (uint32_t i = 0, i_end = mArray.Length(); i < i_end; ++i) {
    result->mArray[i] = mArray[i]->Clone();
    MOZ_ASSERT(result->mArray[i]);
  }
  return result.forget();
}

NS_IMETHODIMP
nsMediaList::GetMediaText(nsAString& aMediaText)
{
  GetText(aMediaText);
  return NS_OK;
}

// "sheet" should be a StyleSheet and "doc" should be an
// nsCOMPtr<nsIDocument>
#define BEGIN_MEDIA_CHANGE(sheet, doc)                         \
  if (sheet) {                                                 \
    doc = sheet->GetAssociatedDocument();                      \
  }                                                            \
  mozAutoDocUpdate updateBatch(doc, UPDATE_STYLE, true);       \
  if (sheet) {                                                 \
    sheet->WillDirty();                                        \
  }

#define END_MEDIA_CHANGE(sheet, doc)                           \
  if (sheet) {                                                 \
    sheet->DidDirty();                                         \
  }                                                            \
  /* XXXldb Pass something meaningful? */                      \
  if (doc) {                                                   \
    doc->StyleRuleChanged(sheet, nullptr);                     \
  }


NS_IMETHODIMP
nsMediaList::SetMediaText(const nsAString& aMediaText)
{
  nsCOMPtr<nsIDocument> doc;

  BEGIN_MEDIA_CHANGE(mStyleSheet, doc)

  SetText(aMediaText);

  END_MEDIA_CHANGE(mStyleSheet, doc)

  return NS_OK;
}

NS_IMETHODIMP
nsMediaList::GetLength(uint32_t* aLength)
{
  NS_ENSURE_ARG_POINTER(aLength);

  *aLength = Length();
  return NS_OK;
}

NS_IMETHODIMP
nsMediaList::Item(uint32_t aIndex, nsAString& aReturn)
{
  bool dummy;
  IndexedGetter(aIndex, dummy, aReturn);
  return NS_OK;
}

void
nsMediaList::IndexedGetter(uint32_t aIndex, bool& aFound, nsAString& aReturn)
{
  if (aIndex < Length()) {
    aFound = true;
    aReturn.Truncate();
    mArray[aIndex]->AppendToString(aReturn);
  } else {
    aFound = false;
    SetDOMStringToNull(aReturn);
  }
}

NS_IMETHODIMP
nsMediaList::DeleteMedium(const nsAString& aOldMedium)
{
  nsresult rv = NS_OK;
  nsCOMPtr<nsIDocument> doc;

  BEGIN_MEDIA_CHANGE(mStyleSheet, doc)

  rv = Delete(aOldMedium);
  if (NS_FAILED(rv))
    return rv;

  END_MEDIA_CHANGE(mStyleSheet, doc)

  return rv;
}

NS_IMETHODIMP
nsMediaList::AppendMedium(const nsAString& aNewMedium)
{
  nsresult rv = NS_OK;
  nsCOMPtr<nsIDocument> doc;

  BEGIN_MEDIA_CHANGE(mStyleSheet, doc)

  rv = Append(aNewMedium);
  if (NS_FAILED(rv))
    return rv;

  END_MEDIA_CHANGE(mStyleSheet, doc)

  return rv;
}

nsresult
nsMediaList::Delete(const nsAString& aOldMedium)
{
  if (aOldMedium.IsEmpty())
    return NS_ERROR_DOM_NOT_FOUND_ERR;

  for (int32_t i = 0, i_end = mArray.Length(); i < i_end; ++i) {
    nsMediaQuery* query = mArray[i];

    nsAutoString buf;
    query->AppendToString(buf);
    if (buf == aOldMedium) {
      mArray.RemoveElementAt(i);
      return NS_OK;
    }
  }

  return NS_ERROR_DOM_NOT_FOUND_ERR;
}

nsresult
nsMediaList::Append(const nsAString& aNewMedium)
{
  if (aNewMedium.IsEmpty())
    return NS_ERROR_DOM_NOT_FOUND_ERR;

  Delete(aNewMedium);

  nsresult rv = NS_OK;
  nsTArray<nsAutoPtr<nsMediaQuery> > buf;
  mArray.SwapElements(buf);
  SetText(aNewMedium);
  if (mArray.Length() == 1) {
    nsMediaQuery *query = mArray[0].forget();
    if (!buf.AppendElement(query)) {
      delete query;
      rv = NS_ERROR_OUT_OF_MEMORY;
    }
  }

  mArray.SwapElements(buf);
  return rv;
}
