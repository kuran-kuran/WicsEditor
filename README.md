# WicsEditor
WICSエディタ + インタプリタ + コンパイラです。  

## 対応機種
Windows11で動作します。  
MZ-80BまたはMZ-2000/2200のWICSプログラムを編集、実行、コンパイルできます。  

## 使い方
WICSを入力して「実行」-「ソース」を実行で動作を確認します。  
動作確認が終わったら「ファイル」-「MZ-80B/TS-1000用にコンパイル」を選びます  
「TS-1000利用型」を選ぶとWICSをコンパイルします  
「TS-1000非依存」を選ぶとWICSをコンパイルしてTS-1000に依存しないバイナリ作成します  
「WICSCOMP互換 2パス」「WICSCOMP互換 4パス」を選ぶと実機に近い処理でWICSをコンパイルします  
するとmztファイルが作成されます。  
MZ-80BでTS-1000を起動して作成されたmztを読み込むと起動できます。  
「機種」-「MZ-2000 / TS-2000」を選択するとMZ-2000/2200版TS-2000用のバイナリを作成します。  

## フォントファイルについて
通常は font.png を読み込みますがエミュレータ用の FONT.ROM があった場合はそちらを優先して読み込みます。  
またDumpListEditorに添付されているMZ80B-FONT.ttfがインストールされている場合はそれを使って文字を表示します。  

## ダウンロード
https://github.com/kuran-kuran/WicsEditor/releases

## 注意
完全にCodexで作成したため作者は内容を全く理解していません。  
そのため自己責任で使用お願いします。  

## ライセンス
WicsEditorはMIT Licenseとします。  

## 作者について
- Twitter
https://twitter.com/kuran_kuran

- アルゴの記憶
https://daimonsoft.info/argo/
