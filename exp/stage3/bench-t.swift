// exp/stage3/bench-compile.zsh が swiftc -O -c でコンパイルする小さな入力 (12-12)。中身の速さではなく、swift-driver と
// swift-frontend を起こして型の検査と最適化を一通り走らせるため
import Foundation

protocol Shape { var area: Double { get } }
struct Circle: Shape { var r: Double; var area: Double { .pi * r * r } }
struct Rect: Shape { var w: Double; var h: Double; var area: Double { w * h } }

struct Stack<Element> {
	private var items: [Element] = []
	mutating func push(_ x: Element) { items.append(x) }
	mutating func pop() -> Element? { items.popLast() }
	var count: Int { items.count }
}

func total<S: Sequence>(_ s: S) -> Double where S.Element == any Shape {
	s.reduce(0) { $0 + $1.area }
}

public func run(_ n: Int) -> String {
	var st = Stack<any Shape>()
	for i in 0..<n {
		if i % 2 == 0 { st.push(Circle(r: Double(i))) } else { st.push(Rect(w: Double(i), h: 2)) }
	}
	var shapes: [any Shape] = []
	while let s = st.pop() { shapes.append(s) }
	let byKind = Dictionary(grouping: shapes) { $0 is Circle ? "circle" : "rect" }
	let names = byKind.keys.sorted().map { "\($0)=\(byKind[$0]!.count)" }.joined(separator: ",")
	return String(format: "%.1f ", total(shapes)) + names
}
