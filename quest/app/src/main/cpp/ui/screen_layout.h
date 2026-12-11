#pragma once

#include <cstdint>
#include <string>

// 画面の配置・見え方（ScreenLayout）と、コントローラーでの操作（つかむ・操作バー）の計算。
// GL にも OpenXR にも Android にも依存しないので、ホスト上の単体テスト（tests/）からそのまま呼べる。
// 座標は OpenXR の LOCAL space と同じ右手系・+Y 上・-Z 前方（m）。docs/tasks.md フェーズ 8 用

struct Vec3f {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct Quatf {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;
};

struct Posef {
    Quatf orientation;
    Vec3f position;
};

// q で v を回転する
Vec3f Rotate(const Quatf& q, const Vec3f& v);
// a の後に b を回す合成（a * b）
Quatf Multiply(const Quatf& a, const Quatf& b);
// a · b（b を a の座標系で表したものを外側へ）
Posef Multiply(const Posef& a, const Posef& b);
Posef Inverse(const Posef& p);
// 向きの -Z（前方）を保ったまま roll を捨て、yaw（Y 軸）→ pitch（X 軸）だけの回転にする。
// 真上・真下を向いているときは +Y 軸から yaw を決める
Quatf RemoveRoll(const Quatf& q);

// 値の範囲（操作バーのスライドバーと、保存・setprop の検証に使う）
constexpr float kMinAngleDeg = 20.0f;
constexpr float kMaxAngleDeg = 180.0f;
constexpr float kMinDistance = 0.5f;
constexpr float kMaxDistance = 100.0f;
// 丸まり具合がこれ以下なら平面（quad）で出す
constexpr float kFlatCurve = 0.02f;

// 画面の状態。表示の正はこれ（setprop は起動後に変わったときだけ反映する）
struct ScreenLayout {
    // 画面の表面の中心（LOCAL space）。向きの -Z が視聴者から画面へ向かう方向（+Z の法線が視聴者側）。
    // roll は持たない（常に水平）
    Posef pose;
    float distance = 20.0f;  // 視聴者から画面中心までの距離（m）
    float angleDeg = 80.0f;  // 見た目の幅（度）。アーク長 W = distance * angle
    float curve = 1.0f;      // 丸まり具合 0（平面）〜 1（視聴者中心のシリンダー）
    bool sharpen = true;     // XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB
};

// 画面の幅（アーク長、m）と高さ（m）
float ScreenWidth(const ScreenLayout& layout);
float ScreenHeight(const ScreenLayout& layout, float aspect);

// 提出するコンポジションレイヤーの形
struct LayerShape {
    bool cylinder = false;
    // cylinder: 円筒の軸上の点（向きは画面と同じ。-Z に radius 進むと画面中心）。quad: 画面中心
    Posef pose;
    float radius = 0.0f;        // cylinder のみ
    float centralAngle = 0.0f;  // cylinder のみ（ラジアン）
    float width = 0.0f;         // アーク長 / quad の幅（m）
    float height = 0.0f;        // m
};

// curve > kFlatCurve かつ allowCylinder ならシリンダー（R = d / c、centralAngle = W / R、
// 軸 = 画面中心 - R * 前方）、それ以外は画面中心に W x W/aspect の quad
LayerShape ComputeLayerShape(const ScreenLayout& layout, float aspect, bool allowCylinder);

// 頭の yaw・pitch 方向の distance 先に画面中心を置き、画面を視聴者に向ける（distance・angle・curve は保つ）
void RecenterLayout(ScreenLayout* layout, const Posef& head);
// 視聴者（head）→ 画面中心の方向を保ったまま距離を変える（向きは保つ）
void SetLayoutDistance(ScreenLayout* layout, const Vec3f& head, float distance);

struct Ray {
    Vec3f origin;
    Vec3f direction;  // 正規化済み
};

// コントローラーの aim pose から、その -Z 方向のレイを作る
Ray MakeAimRay(const Posef& aim);

struct RayHit {
    bool hit = false;
    float t = 0.0f;       // レイの原点からの距離（m）
    Vec3f point;          // 当たった位置
    Quatf facing;         // 当たった面の向き（+Z が法線でレイの原点側）
    float x = 0.0f;       // 面上の位置（中心から右へ、m。シリンダーはアーク長）
    float y = 0.0f;       // 面上の位置（中心から上へ、m）
};

// レイと、pose を中心とする width x height の平面（+Z 向き）。bounded が false なら範囲外も返す
RayHit HitQuad(const Posef& pose, float width, float height, const Ray& ray, bool bounded = true);
// レイと画面（shape に従い quad かシリンダーの内側・外側）。最も近い当たりを返す
RayHit HitScreen(const LayerShape& shape, const Ray& ray);

// 画面の上端・下端の中央の外側に、画面と同じ向きで高さ quadHeight の quad を置く pose
Posef AttachedQuadPose(const ScreenLayout& layout, float aspect, float quadHeight, float gap, bool above);

// 操作バー。テクスチャ上の配置（ピクセル）はヒットテストと描画で共有する
constexpr int kBarPixelWidth = 768;
constexpr int kBarPixelHeight = 256;
constexpr int kBarRows = 4;
constexpr int kBarTrackX0 = 200;  // スライドバー / スイッチの左端
constexpr int kBarTrackX1 = 584;  // スライドバーの右端
constexpr int kBarTrackMargin = 12;  // 端の少し外側を押しても拾う
constexpr int kBarValueX = 600;   // 現在値の表示位置
constexpr float kBarWidthRatio = 0.5f;  // 画面の幅（W）に対する操作バーの幅
constexpr float kBarGapRatio = 0.02f;   // 画面の上端との隙間（W に対する比）

enum class BarControl {
    kNone = -1,
    kCurve = 0,     // 丸まり具合 0〜1
    kSize = 1,      // 大きさ（angleDeg）20〜120
    kDistance = 2,  // 距離 0.5〜30（対数）
    kSharpen = 3,   // シャープニングのスイッチ
};

struct BarGeometry {
    Posef pose;
    float width = 0.0f;
    float height = 0.0f;
};

BarGeometry ComputeBarGeometry(const ScreenLayout& layout, float aspect);
// 操作バー上の位置（u: 左 0 → 右 1、v: 上 0 → 下 1）にある操作
BarControl BarControlAt(float u, float v);
// 面上の位置（HitQuad の x, y）から u, v へ
void BarUv(const BarGeometry& bar, float x, float y, float* u, float* v);
// スライドバーの位置 u（範囲外は端に丸める）に対応する値
float SliderValueAt(BarControl control, float u);
// 今の値のスライドバー上の位置（0〜1）
float SliderFraction(BarControl control, const ScreenLayout& layout);
// スライドバーの値を layout に反映する（kDistance は head からの方向を保つ）
void ApplySliderValue(BarControl control, float value, const Vec3f& head, ScreenLayout* layout);

// つかんでいる間の状態。relative = C0⁻¹ · S0
struct GrabState {
    Posef relative;
};

GrabState BeginGrab(const Posef& controller, const Posef& screen);
// S = C · relative、roll を捨てる
Posef GrabbedScreenPose(const GrabState& grab, const Posef& controller);
// つかんだままレイ方向（コントローラーの -Z）に meters だけ押し出す（負なら引き寄せる）。
// 結果の頭からの距離が [kMinDistance, kMaxDistance] を出る方向には動かさない
void PushGrab(GrabState* grab, const Posef& controller, const Vec3f& head, float meters);

// 両手操作（Immersed 風のピンチズーム＆移動）用の状態
struct TwoHandGrabState {
    GrabState midGrab;
    float startHandDist = 0.08f;
    float startAngleDeg = 80.0f;
};

// 両手の aim pose から中点位置＋平均前方向きの仮想ポーズを作る（roll なし）
Posef MakeMidHandPose(const Posef& hand0, const Posef& hand1);
// 両手つかみ開始時の状態を記録する
TwoHandGrabState BeginTwoHandGrab(const Posef& hand0, const Posef& hand1, const ScreenLayout& layout);
// 両手の移動で画面を動かし、両手の距離比で画面幅（angleDeg）をズームする。
// pushMeters != 0 のときは中点レイ方向へ奥行きも押し引きする
void UpdateTwoHandGrab(TwoHandGrabState* state, const Posef& hand0, const Posef& hand1,
                       const Vec3f& head, float pushMeters, ScreenLayout* layout);

// 片手ぶんの入力（0: 左, 1: 右）
struct HandInput {
    bool active = false;  // aim pose が有効
    Posef aim;
    float trigger = 0.0f;  // 0〜1
    float squeeze = 0.0f;  // 0〜1（グリップ）
    float stickY = 0.0f;   // 親指スティックの前後（前が正）
};

struct CursorInfo {
    bool visible = false;
    Vec3f position;
    Quatf facing;
    float distance = 0.0f;  // レイの原点からの距離（カーソルの大きさを決める）
    bool pressed = false;   // トリガー / ピンチ押下中（カーソルの見た目フィードバック用）
};

constexpr float kTriggerPress = 0.6f;
constexpr float kTriggerRelease = 0.4f;
constexpr float kPushSpeed = 1.5f;       // m/s（スティックを倒し切ったとき）
constexpr float kStickDeadzone = 0.2f;
constexpr int64_t kBarHideAfterMicros = 3 * 1000 * 1000;

// レイでの操作（つかむ・操作バー）の状態機械。毎フレーム 1 回 Update を呼ぶ
class ScreenInteraction {
public:
    // layout を操作に合わせて更新する。変わったら true。
    // head は今の頭の位置、dtSeconds は前フレームからの経過時間
    bool Update(ScreenLayout* layout, float aspect, bool allowCylinder, const Vec3f& head,
                const HandInput hands[2], float dtSeconds, int64_t nowMicros);

    bool BarVisible() const { return barVisible_; }
    // 表示・ヒットテストに使う操作バーの配置（スライドバーのドラッグ中は開始時の配置に固定する）
    const BarGeometry& Bar() const { return bar_; }
    const CursorInfo& Cursor(int hand) const { return cursors_[hand]; }
    // ドラッグ中の操作（無ければ kNone）とレイが指している操作
    BarControl ActiveControl() const { return mode_ == Mode::kSlider ? control_ : BarControl::kNone; }
    BarControl HoveredControl() const { return hovered_; }
    bool Grabbing() const { return mode_ == Mode::kGrab; }

private:
    enum class Mode { kIdle, kGrab, kSlider };

    Mode mode_ = Mode::kIdle;
    int owner_ = -1;
    BarControl control_ = BarControl::kNone;
    GrabState grab_;
    bool triggerDown_[2] = {false, false};
    bool barVisible_ = false;
    int64_t lastHoverMicros_ = 0;
    BarGeometry bar_;
    BarControl hovered_ = BarControl::kNone;
    CursorInfo cursors_[2];
};

// 保存形式（key=value のテキスト）
std::string SerializeLayout(const ScreenLayout& layout);
// text を読んで out に入れる。壊れた値・範囲外・無い項目は defaults の値にする。
// 戻り値は pose が有効に読めたか（false なら out->pose は defaults.pose。呼び出し側で頭の正面に置き直す）
bool ParseLayout(const std::string& text, const ScreenLayout& defaults, ScreenLayout* out);
